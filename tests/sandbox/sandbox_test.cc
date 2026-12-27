// Each check runs in a forked child, which enters a sandbox, tries something
// and reports the outcome through its exit status.

#include "sandbox/sandbox.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "ipc/shared_blob.h"
#include "sandbox/process.h"
#include "sandbox/view.h"
#include "test.h"

using namespace twb;
using sandbox::Policy;

namespace {

constexpr int kBlocked = 128 + SIGSYS;
enum Outcome { Denied = 0, Allowed = 1 };

// All tests run once more as on a kernel without Landlock.
const bool withoutLandlock = std::getenv("TWB_TEST_WITHOUT_LANDLOCK") != nullptr ||
                             ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION) < 1;
long landlockVersion() {
  return withoutLandlock ? 0 : ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
}

// A child process, without Landlock in the namespaces that launch() would give it.
pid_t startChild(Policy policy) {
  if (!withoutLandlock) return ::fork();
  const sandbox::IdMaps maps;
  const unsigned long flags = CLONE_NEWUSER | CLONE_NEWPID | (policy == Policy::Network ? 0ul : CLONE_NEWNET);
  const auto pid = static_cast<pid_t>(::syscall(SYS_clone, flags | SIGCHLD, nullptr, nullptr, nullptr, 0));
  if (pid == 0) {
    if (!sandbox::mapIds(maps)) ::_exit(99);
    sandbox::ignoreLandlockForTests();
  }
  return pid;
}

// Exit status of the child, or -signal. `attempt` returns true on success.
template <typename F>
int inSandbox(Policy policy, F attempt, const std::vector<std::string>& readable = {},
              const std::vector<std::string>& writable = {}) {
  const pid_t pid = policy == Policy::Browser ? ::fork() : startChild(policy);
  if (pid < 0) return -1000;
  if (pid == 0) {
    if (withoutLandlock) sandbox::ignoreLandlockForTests();
    ::close(STDERR_FILENO);
    if (!sandbox::enter(policy, readable, writable, sandbox::Strictness::Partial)) ::_exit(98);
    ::_exit(attempt() ? Allowed : Denied);
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}

bool canOpen(const std::string& path, int flags) { return ::open(path.c_str(), flags, 0600) >= 0; }
bool canSocket(int domain, int type) { return ::socket(domain, type, 0) >= 0; }
bool canMapExecutable() {
  return ::mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) !=
         MAP_FAILED;
}
// The first process of a PID namespace ignores its own signals, and ends by an
// instruction that is not allowed.
bool aborts(Policy policy) {
  const int status = inSandbox(policy, [] { std::abort(); return false; });
  return status == -SIGABRT || (withoutLandlock && (status == -SIGSEGV || status == -SIGTRAP));
}
bool canExec() {
  char* argv[] = {const_cast<char*>("true"), nullptr};
  ::execv("/usr/bin/true", argv);
  return false;
}

}  // namespace

TEST(renderer_can_do_its_work) {
  EXPECT_EQ(inSandbox(Policy::Renderer, [] {
    std::string big(10'000'000, 'x');
    const auto blob = ipc::SharedBlob::create({reinterpret_cast<uint8_t*>(big.data()), big.size()});
    return blob.map(big.size()).has_value();
  }), Allowed);
}

TEST(renderer_has_no_files) {
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return canOpen("/etc/passwd", O_RDONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return canOpen("/tmp/x", O_CREAT | O_WRONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] {
    struct stat st;
    return ::stat("/etc/passwd", &st) == 0 || errno == ENOENT;
  }), Denied);
}

TEST(renderer_has_no_sockets_or_processes) {
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return canSocket(AF_INET, SOCK_STREAM); }), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return canSocket(AF_UNIX, SOCK_STREAM); }), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, canExec), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return ::fork() >= 0; }), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] { return ::kill(::getppid(), 0) == 0; }), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] {
    return ::syscall(SYS_tgkill, 2, 2, 0) == 0 || errno != EPERM;
  }), Denied);
}

TEST(renderer_has_no_executable_memory) {
  EXPECT_EQ(inSandbox(Policy::Renderer, canMapExecutable), Denied);
  EXPECT_EQ(inSandbox(Policy::Renderer, [] {
    void* p = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ::mprotect(p, 4096, PROT_READ | PROT_EXEC) == 0;
  }), Denied);
}

TEST(renderer_abort_still_works) {
  EXPECT(aborts(Policy::Renderer));
}

// For workers. The threads are in the same sandbox.
TEST(renderer_can_have_threads) {
  EXPECT_EQ(inSandbox(Policy::Renderer, [] {
    bool ran = false;
    std::thread([&] {
      pthread_attr_t attributes;
      ran = ::pthread_getattr_np(::pthread_self(), &attributes) == 0 && !canOpen("/etc/passwd", O_RDONLY);
    }).join();
    return ran;
  }), Allowed);
}

TEST(gpu_can_use_libraries_and_threads) {
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canOpen("/usr/bin/env", O_RDONLY); }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canSocket(AF_UNIX, SOCK_STREAM); }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Gpu, canMapExecutable), Allowed);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] {
    bool ran = false;
    std::thread([&] { ran = true; }).join();
    return ran;
  }), Allowed);
}

TEST(gpu_reaches_abstract_sockets_only_for_x11) {
  const UniqueFd server(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const std::string name = "twb-test-" + std::to_string(::getpid());
  std::copy(name.begin(), name.end(), address.sun_path + 1);
  const auto* a = reinterpret_cast<const sockaddr*>(&address);
  const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  EXPECT(::bind(server.get(), a, size) == 0 && ::listen(server.get(), 5) == 0);
  const auto connects = [&] {
    return ::connect(::socket(AF_UNIX, SOCK_STREAM, 0), a, size) == 0;
  };
  ::unsetenv("DISPLAY");
  // Kernels before 6.12 cannot restrict this.
  const long abi = landlockVersion();
  EXPECT_EQ(inSandbox(Policy::Gpu, connects), abi >= 6 || withoutLandlock ? Denied : Allowed);
  ::setenv("DISPLAY", ":0", 1);
  // In its own network namespace there are no others. The socket file remains.
  EXPECT_EQ(inSandbox(Policy::Gpu, connects), withoutLandlock ? Denied : Allowed);
  ::unsetenv("DISPLAY");
}

TEST(gpu_has_no_user_files_network_or_programs) {
  char path[] = "/tmp/twb-sandbox-XXXXXX";
  const int fd = ::mkstemp(path);
  EXPECT(fd >= 0);
  ::close(fd);
  const std::string file = path;
  EXPECT_EQ(inSandbox(Policy::Gpu, [&] { return canOpen(file, O_RDONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Gpu, [&] { return canOpen(file + "2", O_CREAT | O_WRONLY); }), Denied);
  ::unlink(path);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canOpen("/usr/bin/env", O_WRONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canSocket(AF_INET, SOCK_STREAM); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canSocket(AF_INET6, SOCK_DGRAM); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Gpu, canExec), Denied);
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return ::unshare(CLONE_NEWUSER) == 0; }), Denied);
}

TEST(gpu_sees_no_other_processes) {
  EXPECT_EQ(inSandbox(Policy::Gpu, [] {
    return canOpen("/proc/self/maps", O_RDONLY) && canOpen("/proc/thread-self/stat", O_RDONLY) &&
           canOpen("/proc/cpuinfo", O_RDONLY) && canOpen("/proc/sys/kernel/osrelease", O_RDONLY);
  }), Allowed);
  const std::string other = "/proc/" + std::to_string(::getpid());
  EXPECT(canOpen(other + "/cmdline", O_RDONLY));
  EXPECT_EQ(inSandbox(Policy::Gpu, [&] { return canOpen(other + "/cmdline", O_RDONLY); }), Denied);
  if (withoutLandlock) return;  // it has a /proc of its own, without others
  EXPECT_EQ(inSandbox(Policy::Gpu, [] { return canOpen("/proc", O_RDONLY | O_DIRECTORY); }), Denied);
}

TEST(gpu_finds_the_display_and_no_other_sockets) {
  char path[] = "/tmp/twb-sandbox-XXXXXX";
  EXPECT(::mkdtemp(path) != nullptr);
  const std::string root = path;
  std::vector<UniqueFd> servers;
  const auto addressOf = [&](const char* name) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    (root + "/" + name).copy(a.sun_path, sizeof a.sun_path - 1);
    return a;
  };
  for (const char* name : {"wayland-7", "bus"}) {
    const sockaddr_un a = addressOf(name);
    servers.emplace_back(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    EXPECT(::bind(servers.back().get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0);
    EXPECT(::listen(servers.back().get(), 5) == 0);
  }
  const auto connects = [&](const char* name) {
    const sockaddr_un a = addressOf(name);
    return ::connect(::socket(AF_UNIX, SOCK_STREAM, 0), reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0;
  };
  ::setenv("XDG_RUNTIME_DIR", root.c_str(), 1);
  ::setenv("WAYLAND_DISPLAY", "wayland-7", 1);
  EXPECT_EQ(inSandbox(Policy::Gpu, [&] { return connects("wayland-7"); }), Allowed);
  // Landlock knows no rule for sockets, but in a view of its own the others are not there.
  if (withoutLandlock) EXPECT_EQ(inSandbox(Policy::Gpu, [&] { return connects("bus"); }), Denied);
  ::unsetenv("WAYLAND_DISPLAY");
  std::filesystem::remove_all(root);
}

TEST(gpu_can_give_up_connections) {
  EXPECT_EQ(inSandbox(Policy::Gpu, [] {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return true;
    std::atomic<bool> go = false, open = true;
    std::thread before([&] {
      while (!go) std::this_thread::yield();
      open = canSocket(AF_UNIX, SOCK_STREAM);
    });
    sandbox::forbidConnections();
    go = true;
    before.join();
    char c = 'x';
    const bool keepsOld = ::write(pair[0], &c, 1) == 1 && ::read(pair[1], &c, 1) == 1;
    sockaddr_un to{};
    to.sun_family = AF_UNIX;
    const bool connects = ::connect(pair[0], reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 || errno != EACCES;
    return open || canSocket(AF_UNIX, SOCK_STREAM) || connects || !keepsOld;
  }), Denied);
}

// What one tab, or a process that serves them, can do to another tab.
TEST(processes_cannot_reach_each_other) {
  int ready[2];
  EXPECT(::pipe(ready) == 0);
  const pid_t tab = startChild(Policy::Renderer);
  if (tab == 0) {
    sandbox::enter(Policy::Renderer);
    [[maybe_unused]] const ssize_t n = ::write(ready[1], "x", 1);
    for (;;) ::poll(nullptr, 0, 1000);
  }
  char c;
  EXPECT(::read(ready[0], &c, 1) == 1);
  static char secret[] = "secret";
  const auto reads = [&] {
    char out[sizeof secret];
    const iovec to{out, sizeof out}, from{secret, sizeof secret};
    return ::process_vm_readv(tab, &to, 1, &from, 1, 0) > 0;
  };
  const auto traces = [&] { return ::ptrace(PTRACE_SEIZE, tab, nullptr, nullptr) == 0; };
  const auto kills = [&] { return ::kill(tab, SIGKILL) == 0; };
  const auto opens = [&] {
    const std::string proc = "/proc/" + std::to_string(tab);
    return canOpen(proc + "/mem", O_RDONLY) || canOpen(proc + "/environ", O_RDONLY) || canOpen(proc + "/fd", O_RDONLY);
  };
  EXPECT_EQ(inSandbox(Policy::Renderer, reads), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, traces), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, kills), kBlocked);
  EXPECT_EQ(inSandbox(Policy::Renderer, opens), Denied);
  // Kernels before 6.12 cannot restrict signals.
  const long abi = landlockVersion();
  for (const Policy p : {Policy::Gpu, Policy::Network}) {
    EXPECT_EQ(inSandbox(p, reads), Denied);
    EXPECT_EQ(inSandbox(p, traces), Denied);
    EXPECT_EQ(inSandbox(p, opens), Denied);
    if (abi >= 6 || withoutLandlock || p == Policy::Network) EXPECT_EQ(inSandbox(p, kills), Denied);
  }
  int status = 0;
  EXPECT_EQ(::waitpid(tab, &status, WNOHANG), 0);  // still there
  ::kill(tab, SIGKILL);
  ::waitpid(tab, &status, 0);
  ::close(ready[0]);
  ::close(ready[1]);
}

TEST(browser_has_only_the_files_it_is_given) {
  char path[] = "/tmp/twb-sandbox-XXXXXX";
  EXPECT(::mkdtemp(path) != nullptr);
  const std::string root = path;
  for (const char* d : {"/profile", "/fonts", "/other"}) {
    ::mkdir((root + d).c_str(), 0700);
    ::close(::open((root + d + "/file").c_str(), O_CREAT | O_WRONLY, 0600));
  }
  const auto attempt = [&](auto what) {
    return inSandbox(Policy::Browser, what, {root + "/fonts", root + "/missing"}, {root + "/profile"});
  };
  EXPECT_EQ(attempt([&] {
    return canOpen(root + "/profile/new", O_CREAT | O_RDWR) && canOpen(root + "/profile/file", O_RDWR) &&
           ::rename((root + "/profile/new").c_str(), (root + "/profile/file").c_str()) == 0 &&
           canOpen(root + "/fonts/file", O_RDONLY);
  }), Allowed);
  EXPECT_EQ(attempt([&] { return canOpen(root + "/fonts/file", O_WRONLY); }), Denied);
  EXPECT_EQ(attempt([&] { return canOpen(root + "/other/file", O_RDONLY); }), Denied);
  EXPECT_EQ(attempt([&] { return canOpen(root + "/other/new", O_CREAT | O_WRONLY); }), Denied);
  EXPECT_EQ(attempt([&] {
    if (!canOpen(root, O_RDONLY | O_DIRECTORY)) return false;
    return std::filesystem::exists(root + "/other");  // in a view of its own, only what it is given
  }), Denied);
  EXPECT_EQ(attempt([&] {
    return ::rename((root + "/profile/file").c_str(), (root + "/other/moved").c_str()) == 0;
  }), Denied);
  // Programs start, but not from where it can write, and with no more rights than it has.
  EXPECT_EQ(attempt([] { return canExec(); }), Denied);  // which is the 0 of "true"
  EXPECT_EQ(attempt([&] {
    ::execl("/usr/bin/cat", "cat", (root + "/other/file").c_str(), nullptr);
    return false;
  }), 1);
  // The others can still confine themselves further.
  for (const Policy p : {Policy::Renderer, Policy::Gpu, Policy::Network}) {
    EXPECT_EQ(attempt([&] { return inSandbox(p, [] { return true; }) == Allowed; }), Allowed);
    EXPECT_EQ(attempt([&] {
      return inSandbox(p, [&] { return canOpen(root + "/profile/file", O_RDONLY); }) == Denied;
    }), Allowed);
  }
  std::filesystem::remove_all(path);
}

TEST(files_reads_all_and_writes_one_directory) {
  if (withoutLandlock) return;  // there only system calls are limited
  char directory[] = "/tmp/twb-sandbox-XXXXXX";
  EXPECT(::mkdtemp(directory) != nullptr);
  const std::string root = directory;
  std::filesystem::create_directory(root + "/downloads");
  EXPECT(canOpen(root + "/secret", O_CREAT | O_WRONLY));
  const auto run = [&](auto what) { return inSandbox(Policy::Files, what, {}, {root + "/downloads"}); };
  EXPECT_EQ(run([&] { return canOpen(root + "/secret", O_RDONLY); }), Allowed);
  EXPECT_EQ(run([&] { return canOpen(root + "/secret", O_WRONLY); }), Denied);
  EXPECT_EQ(run([&] { return canOpen(root + "/new", O_CREAT | O_WRONLY); }), Denied);
  EXPECT_EQ(run([&] { return ::unlink((root + "/secret").c_str()) == 0; }), Denied);
  const std::string part = root + "/downloads/a.part", whole = root + "/downloads/a";
  EXPECT_EQ(run([&] { return canOpen(part, O_CREAT | O_EXCL | O_WRONLY) && ::rename(part.c_str(), whole.c_str()) == 0 && ::unlink(whole.c_str()) == 0; }), Allowed);
  EXPECT_EQ(run([&] { return ::rename((root + "/secret").c_str(), whole.c_str()) == 0; }), Denied);
  std::filesystem::remove_all(root);
}

TEST(files_has_no_network_or_programs) {
  EXPECT_EQ(inSandbox(Policy::Files, [] { return canSocket(AF_UNIX, SOCK_STREAM); }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Files, [] { return canSocket(AF_INET, SOCK_STREAM); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Files, canExec), Denied);
  EXPECT_EQ(inSandbox(Policy::Files, [] { return ::fork() >= 0; }), Denied);
}

TEST(network_can_resolve_and_connect) {
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    addrinfo* found = nullptr;
    const bool ok = ::getaddrinfo("localhost", "80", nullptr, &found) == 0;
    if (ok) ::freeaddrinfo(found);
    return ok;
  }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    return canSocket(AF_INET, SOCK_STREAM) && canSocket(AF_INET6, SOCK_DGRAM) &&
           canSocket(AF_NETLINK, SOCK_RAW);
  }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canSocket(AF_UNIX, SOCK_STREAM); }), Denied);
  // Refused by the machine, not by the sandbox.
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(1);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return ::connect(::socket(AF_INET, SOCK_STREAM, 0), reinterpret_cast<sockaddr*>(&to),
                     sizeof to) == 0 || errno == ECONNREFUSED;
  }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canOpen("/etc/hosts", O_RDONLY); }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    return ::dlopen("libnss_dns.so.2", RTLD_NOW) != nullptr;
  }), Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    bool ran = false;
    std::thread([&] { ran = true; }).join();
    return ran;
  }), Allowed);
}

TEST(network_has_no_user_files) {
  char path[] = "/tmp/twb-sandbox-XXXXXX";
  const int fd = ::mkstemp(path);
  EXPECT(fd >= 0);
  ::close(fd);
  const std::string file = path;
  EXPECT_EQ(inSandbox(Policy::Network, [&] { return canOpen(file, O_RDONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [&] { return canOpen(file, O_WRONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [&] { return canOpen(file + "2", O_CREAT | O_WRONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [&] { return ::unlink(file.c_str()) == 0; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [&] { return ::chmod(file.c_str(), 0777) == 0; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canOpen("/usr/bin/env", O_RDONLY); }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canOpen("/proc/self/environ", O_RDONLY); }), Denied);
  // Unless named by the caller, and then only for reading.
  const auto withFile = [&](int flags) {
    return inSandbox(Policy::Network, [&] { return canOpen(file, flags); }, {file});
  };
  EXPECT_EQ(withFile(O_RDONLY), Allowed);
  EXPECT_EQ(withFile(O_WRONLY), Denied);
  ::unlink(path);
}

TEST(network_can_write_only_where_it_is_told) {
  char path[] = "/tmp/twb-sandbox-XXXXXX";
  EXPECT(::mkdtemp(path) != nullptr);
  const std::string ours = std::string(path) + "/ours", other = std::string(path) + "/other";
  ::mkdir(ours.c_str(), 0700);
  ::mkdir(other.c_str(), 0700);
  const auto attempt = [&](auto what) { return inSandbox(Policy::Network, what, {}, {ours}); };
  EXPECT_EQ(attempt([&] {
    return canOpen(ours + "/a", O_CREAT | O_RDWR) && ::rename((ours + "/a").c_str(), (ours + "/b").c_str()) == 0 &&
           canOpen(ours + "/b", O_RDONLY) && ::unlink((ours + "/b").c_str()) == 0;
  }), Allowed);
  EXPECT_EQ(attempt([&] { return canOpen(other + "/a", O_CREAT | O_RDWR); }), Denied);
  EXPECT_EQ(attempt([&] { return canOpen(ours + "/../other/a", O_CREAT | O_RDWR); }), Denied);
  // Links lead nowhere either.
  EXPECT_EQ(attempt([&] {
    return ::symlink(other.c_str(), (ours + "/link").c_str()) == 0 && canOpen(ours + "/link/a", O_CREAT | O_RDWR);
  }), Denied);
  EXPECT_EQ(attempt([&] {
    const int fd = ::open((ours + "/program").c_str(), O_CREAT | O_RDWR, 0700);
    return fd >= 0 && ::write(fd, "#!/bin/sh\n", 10) == 10 && ::close(fd) == 0 &&
           ::execl((ours + "/program").c_str(), "program", nullptr) == 0;
  }), Denied);
  std::filesystem::remove_all(path);
}

TEST(network_cannot_start_or_reach_processes) {
  EXPECT_EQ(inSandbox(Policy::Network, canExec), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return ::fork() >= 0; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return ::vfork() >= 0; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return ::kill(::getppid(), 0) == 0; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    return ::ptrace(PTRACE_ATTACH, ::getppid(), nullptr, nullptr) == 0;
  }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return ::unshare(CLONE_NEWUSER) == 0; }), Denied);
  EXPECT(aborts(Policy::Network));
}

TEST(network_has_no_other_sockets_or_new_code) {
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canSocket(AF_PACKET, SOCK_RAW) || errno != EAFNOSUPPORT; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] { return canSocket(AF_VSOCK, SOCK_STREAM) || errno != EAFNOSUPPORT; }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    return ::listen(::socket(AF_INET, SOCK_STREAM, 0), 1) == 0;
  }), Denied);
  // Kernels before 6.7 cannot restrict this.
  const long abi = landlockVersion();
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return ::bind(::socket(AF_INET, SOCK_STREAM, 0), reinterpret_cast<sockaddr*>(&at), sizeof at) == 0;
  }), abi >= 4 ? Denied : Allowed);
  EXPECT_EQ(inSandbox(Policy::Network, canMapExecutable), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    void* p = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ::mprotect(p, 4096, PROT_READ | PROT_EXEC) == 0;
  }), Denied);
  EXPECT_EQ(inSandbox(Policy::Network, [] {
    char c = 'x';
    return ::ioctl(STDIN_FILENO, TIOCSTI, &c) == 0 || errno != EPERM;
  }), Denied);
}

namespace {
std::string runShell(const std::string& script, bool isolate = false,
                     sandbox::Strictness strictness = sandbox::Strictness::Full, bool keepNetwork = false) {
  EventLoop loop;
  std::string how = "not started";
  sandbox::LaunchOptions o;
  o.path = "/bin/sh";
  o.args = {"-c", script};
  o.environment = {"HOME"};
  o.isolate = isolate;
  o.keepNetwork = keepNetwork;
  o.strictness = strictness;
  int fds[2];
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) != 0) return "no socket";
  UniqueFd near(fds[0]);
  const auto p = sandbox::Process::launch(loop, o, UniqueFd(fds[1]), [&](const std::string& h) {
    how = h;
    loop.quit();
  });
  if (p) loop.run();
  return how;
}
}  // namespace

TEST(launch_reports_how_the_child_ended) {
  EXPECT_EQ(runShell("exit 7"), "exit status 7");
  EXPECT_EQ(runShell("kill -9 $$"), "signal 9");
}

TEST(launch_passes_only_the_channel_and_named_variables) {
  ::setenv("TWB_SECRET", "1", 1);
  // The shell itself may open 10 and up; ls opens the directory it lists.
  EXPECT_EQ(runShell("test -e /proc/self/fd/3 && test ! -e /proc/self/fd/4"), "exit status 0");
  EXPECT_EQ(runShell("test -z \"$TWB_SECRET\" && test -n \"$HOME\""), "exit status 0");
}

TEST(launch_keeps_the_user_and_the_network_if_told) {
  const auto run = [](const std::string& script, bool keepNetwork) {
    return runShell(script, true, sandbox::Strictness::Full, keepNetwork);
  };
  if (run("true", true) == "not started") return;
  const std::string user = "test $(id -u) = " + std::to_string(::getuid());
  EXPECT_EQ(run(user, false), "exit status 0");
  EXPECT_EQ(run("test $(tail -n +3 /proc/net/dev | wc -l) = 1", false), "exit status 0");
  char here[256];
  const ssize_t n = ::readlink("/proc/self/ns/net", here, sizeof here);
  EXPECT(n > 0);
  EXPECT_EQ(run("test \"$(readlink /proc/self/ns/net)\" = '" + std::string(here, static_cast<size_t>(n)) + "'", true),
            "exit status 0");
}

TEST(launch_isolates_or_refuses) {
  // Which one depends on the system; running unisolated is never acceptable.
  const std::string how = runShell("test $$ = 1", true);
  if (how == "not started") std::cerr << "note: no user namespaces here, isolation is untested\n";
  EXPECT(how == "exit status 0" || how == "not started");
  EXPECT_EQ(runShell("true", true, sandbox::Strictness::Partial), "exit status 0");
}

TEST(process_is_killed_on_destruction) {
  EventLoop loop;
  sandbox::LaunchOptions o;
  o.path = "/bin/sleep";
  o.args = {"100"};
  int fds[2];
  EXPECT(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) == 0);
  UniqueFd near(fds[0]);
  auto p = sandbox::Process::launch(loop, o, UniqueFd(fds[1]), [](const std::string&) {});
  EXPECT(p != nullptr);
  if (!p) return;
  const pid_t pid = p->pid();
  EXPECT(::kill(pid, 0) == 0);
  p.reset();
  EXPECT(::kill(pid, 0) != 0 && errno == ESRCH);
}
