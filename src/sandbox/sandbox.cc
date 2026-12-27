#include "sandbox/sandbox.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <net/if.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "base/log.h"
#include "base/unique_fd.h"
#include "sandbox/view.h"

#if defined(__x86_64__)
constexpr uint32_t kArchitecture = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr uint32_t kArchitecture = AUDIT_ARCH_AARCH64;
#else
#error "The seccomp filters are written for x86-64 and ARM64."
#endif

namespace twb::sandbox {
namespace {

// ---- Landlock: files, TCP, and processes outside the sandbox ----

// Our own copy, as distribution headers may lack the later fields.
struct RulesetAttr {
  uint64_t fs;
  uint64_t net;
  uint64_t scoped;
};
constexpr uint64_t kIoctlDev = 1ull << 15;
constexpr uint64_t kScopeAbstractSockets = 1;
constexpr uint64_t kScopeSignals = 2;

uint64_t landlockRights(unsigned rights) {
  uint64_t out = 0;
  if (rights & kRead) out |= LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR;
  if (rights & kExecute) out |= LANDLOCK_ACCESS_FS_EXECUTE;
  if (rights & kWrite) {
    out |= LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REMOVE_FILE |
           LANDLOCK_ACCESS_FS_TRUNCATE;
  }
  if (rights & kDevice) out |= kIoctlDev;
  return out;
}

bool landlockIgnored = false;

long landlockVersion() {
  if (landlockIgnored) return 0;
  return std::max(0l, ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION));
}

void allowPath(int ruleset, const std::string& path, uint64_t access) {
  if (!access) return;
  const UniqueFd fd(::open(path.c_str(), O_PATH | O_CLOEXEC));
  if (!fd) return;  // absent on this system
  landlock_path_beneath_attr rule{access, fd.get()};
  if (::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0) return;
  // Rights that apply to directories only are refused for a single file.
  rule.allowed_access &= LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
  TWB_CHECK(::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0)
      << path << ": " << std::strerror(errno);
}

// What /proc says about the system and this process, but not about others: their
// command lines are there for everybody.
void allowOwnProc(int ruleset) {
  const std::unique_ptr<DIR, int (*)(DIR*)> proc(::opendir("/proc"), &::closedir);
  while (const dirent* e = proc ? ::readdir(proc.get()) : nullptr) {
    // Links such as "net" lead to this process.
    if (e->d_name[0] == '.' || (e->d_name[0] >= '0' && e->d_name[0] <= '9') || e->d_type == DT_LNK) continue;
    allowPath(ruleset, std::string("/proc/") + e->d_name, landlockRights(kRead));
  }
  allowPath(ruleset, "/proc/self", landlockRights(kRead));
  // The rule is for the directory as the kernel has it in memory. Stays open for
  // good, or the kernel could forget that and make another.
  [[maybe_unused]] const int pinned = ::open("/proc/self", O_PATH | O_CLOEXEC);
}

void enterLandlock(Policy policy, const std::vector<Grant>& grants, long version) {
  RulesetAttr attr{};
  attr.fs = (1ull << 13) - 1;
  if (version >= 2) attr.fs |= LANDLOCK_ACCESS_FS_REFER;
  if (version >= 3) attr.fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
  if (version >= 4) {
    attr.net = LANDLOCK_ACCESS_NET_BIND_TCP;
    // The network process needs any port to connect to.
    if (policy != Policy::Network && policy != Policy::Browser) attr.net |= LANDLOCK_ACCESS_NET_CONNECT_TCP;
  }
  if (version >= 5) attr.fs |= kIoctlDev;
  if (version >= 6) {
    attr.scoped = kScopeSignals;
    // X11 clients connect to an abstract socket, and libxcb does not go on to
    // the socket file if that is denied.
    const bool usesX11 = (policy == Policy::Gpu || policy == Policy::Browser) && std::getenv("DISPLAY");
    // The bus of the session may have one, too.
    if (!usesX11 && policy != Policy::Files) attr.scoped |= kScopeAbstractSockets;
  }
  const UniqueFd ruleset(
      static_cast<int>(::syscall(SYS_landlock_create_ruleset, &attr, sizeof attr, 0)));
  TWB_CHECK(ruleset) << std::strerror(errno);
  for (const Grant& g : grants) allowPath(ruleset.get(), g.path, landlockRights(g.rights) & attr.fs);
  if (policy == Policy::Gpu) allowOwnProc(ruleset.get());
  TWB_CHECK(::syscall(SYS_landlock_restrict_self, ruleset.get(), 0) == 0) << std::strerror(errno);
}

// ---- What each process may use ----

std::string variable(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

void addGpu(std::vector<Grant>& out) {
  // Notably absent: /home, /root, /run and /var.
  for (const char* path : {"/usr", "/lib", "/lib64", "/opt", "/etc", "/sys"}) out.push_back({path, kRead | kExecute});
  for (const char* path : {"/dev/dri", "/dev/shm", "/dev/null", "/dev/zero", "/dev/nvidiactl",
                           "/dev/nvidia0", "/dev/nvidia-modeset", "/dev/nvidia-uvm", "/dev/udmabuf"}) {
    out.push_back({path, kRead | kWrite | kDevice});
  }
  if (const std::string name = variable("WAYLAND_DISPLAY"); !name.empty()) {
    out.push_back({name[0] == '/' ? name : variable("XDG_RUNTIME_DIR") + "/" + name, 0});
  }
  if (const std::string display = variable("DISPLAY"); !display.empty()) {
    const size_t colon = display.rfind(':');
    const size_t end = display.find('.', colon == std::string::npos ? 0 : colon);
    if (colon != std::string::npos) {
      out.push_back({"/tmp/.X11-unix/X" + display.substr(colon + 1, end == std::string::npos ? end : end - colon - 1), 0});
    }
    // Shows X11 who we are.
    const std::string file = variable("XAUTHORITY");
    out.push_back({!file.empty() ? file : variable("HOME") + "/.Xauthority", kRead});
  }
}

void addNetwork(std::vector<Grant>& out) {
  for (const char* path : {"/usr/lib", "/usr/lib64", "/lib", "/lib64"}) out.push_back({path, kRead | kExecute});
  // All of /etc, because a rule for a single file ends when that file is
  // replaced, as happens to resolv.conf when the computer changes networks.
  // It may be a link to one of the directories in /run.
  for (const char* path : {"/etc", "/run/systemd/resolve", "/run/NetworkManager",
                           "/run/resolvconf", "/run/connman", "/usr/share/ca-certificates",
                           "/usr/share/pki", "/var/lib/ca-certificates"}) {
    out.push_back({path, kRead});
  }
}

void addBrowser(std::vector<Grant>& out) {
  addGpu(out);
  addNetwork(out);
  // To see its children, whose numbers it cannot know yet, and to tell them which
  // user they are.
  out.push_back({"/proc", kRead | kWrite});
  // The programs of the other processes, wherever they are installed. The
  // directory, so that an update does not end the rule.
  char path[4096];
  const ssize_t n = ::readlink("/proc/self/exe", path, sizeof path);
  TWB_CHECK(n > 0 && n < static_cast<ssize_t>(sizeof path)) << std::strerror(errno);
  const std::string self(path, static_cast<size_t>(n));
  out.push_back({self.substr(0, self.rfind('/') + 1), kRead | kExecute});
}

std::vector<Grant> grantsFor(Policy policy, const std::vector<std::string>& readable,
                             const std::vector<std::string>& writable) {
  std::vector<Grant> out;
  if (policy == Policy::Gpu) addGpu(out);
  if (policy == Policy::Network) addNetwork(out);
  if (policy == Policy::Browser) addBrowser(out);
  if (policy == Policy::Files) out.push_back({"/", kRead});
  for (const std::string& path : readable) out.push_back({path, kRead});
  for (const std::string& path : writable) out.push_back({path, kRead | kWrite});
  return out;
}

// ---- seccomp: system calls ----

// Builds a filter as a flat list of "if this call, then" blocks.
class Filter {
 public:
  Filter() {
    load(offsetof(seccomp_data, arch));
    // Other architectures number their system calls differently.
    ifNot(kArchitecture, SECCOMP_RET_KILL_PROCESS);
    load(offsetof(seccomp_data, nr));
#ifdef __x86_64__
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1));  // x32 calls
    ret(SECCOMP_RET_KILL_PROCESS);
#endif
  }

  void on(std::initializer_list<long> calls, uint32_t action) {
    for (const long nr : calls) {
      code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, 1));
      ret(action);
    }
  }

  // If the low half of an argument has any of these bits set.
  void onBits(long nr, unsigned arg, uint32_t bits, uint32_t action) {
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, 4));
    loadArg(arg);
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits, 0, 1));
    ret(action);
    load(offsetof(seccomp_data, nr));
  }

  // If the low half of an argument has none of these bits set.
  void onNoBits(long nr, unsigned arg, uint32_t bits, uint32_t action) {
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, 4));
    loadArg(arg);
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits, 1, 0));
    ret(action);
    load(offsetof(seccomp_data, nr));
  }

  // If two arguments have any of their bits set at the same time.
  void onBothBits(long nr, unsigned arg1, uint32_t bits1, unsigned arg2, uint32_t bits2,
                  uint32_t action) {
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, 6));
    loadArg(arg1);
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits1, 0, 3));
    loadArg(arg2);
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits2, 0, 1));
    ret(action);
    load(offsetof(seccomp_data, nr));
  }

  // Calls with this number or a higher one.
  void onFrom(long nr, uint32_t action) {
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(nr), 0, 1));
    ret(action);
  }

  // If an argument is none of these values.
  void onOther(long nr, unsigned arg, std::initializer_list<uint32_t> values, uint32_t action) {
    const auto n = static_cast<uint8_t>(values.size());
    code_.push_back(
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(nr), 0, static_cast<uint8_t>(n + 3)));
    loadArg(arg);
    uint8_t left = n;
    for (const uint32_t v : values) {
      code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, v, left, 0));
      --left;
    }
    ret(action);
    load(offsetof(seccomp_data, nr));
  }

  // For threads that are already running, too.
  void installForAll(uint32_t otherwise) {
    ret(otherwise);
    sock_fprog program{static_cast<unsigned short>(code_.size()), code_.data()};
    // More than 0 is the thread that could not follow.
    const long result = ::syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
    TWB_CHECK(result == 0) << (result < 0 ? std::strerror(errno) : "a thread has another filter");
  }

  void install(uint32_t otherwise) {
    ret(otherwise);
    sock_fprog program{static_cast<unsigned short>(code_.size()), code_.data()};
    TWB_CHECK(::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0) << std::strerror(errno);
  }

 private:
  void load(size_t offset) {
    code_.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<uint32_t>(offset)));
  }
  void loadArg(unsigned i) { load(offsetof(seccomp_data, args) + i * sizeof(uint64_t)); }
  void ret(uint32_t action) { code_.push_back(BPF_STMT(BPF_RET | BPF_K, action)); }
  void ifNot(uint32_t value, uint32_t action) {
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 1, 0));
    ret(action);
  }

  std::vector<sock_filter> code_;
};

constexpr uint32_t kAllow = SECCOMP_RET_ALLOW;
constexpr uint32_t kTrap = SECCOMP_RET_TRAP;
constexpr uint32_t fail(int error) { return SECCOMP_RET_ERRNO | static_cast<uint32_t>(error); }

void onBlockedCall(int, siginfo_t* info, void*) {
  char text[] = "sandbox: blocked system call 0000\n";
  int nr = info->si_syscall;
  for (size_t i = sizeof text - 3; nr > 0 && text[i] == '0'; --i, nr /= 10) {
    text[i] = static_cast<char>('0' + nr % 10);
  }
  [[maybe_unused]] ssize_t n = ::write(STDERR_FILENO, text, sizeof text - 1);
  ::_exit(128 + SIGSYS);
}

void restrictRenderer() {
  struct sigaction action{};
  action.sa_sigaction = onBlockedCall;
  action.sa_flags = SA_SIGINFO;
  ::sigaction(SIGSYS, &action, nullptr);

  const auto self = static_cast<uint32_t>(::getpid());
  Filter f;
  // Without executable memory, a memory bug cannot be turned into new code.
  f.onBits(SYS_mmap, 2, PROT_EXEC, fail(EACCES));
  f.onBits(SYS_mprotect, 2, PROT_EXEC, fail(EACCES));
  f.onOther(SYS_tgkill, 0, {self}, fail(EPERM));  // abort() signals itself
  f.onOther(SYS_fcntl, 1, {F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_ADD_SEALS, F_GET_SEALS,
                           F_DUPFD_CLOEXEC}, fail(EPERM));
  f.on({SYS_read, SYS_write, SYS_readv, SYS_writev, SYS_pread64, SYS_lseek, SYS_close, SYS_fstat,
        SYS_sendmsg, SYS_recvmsg, SYS_fcntl, SYS_memfd_create, SYS_ftruncate,
        SYS_mmap, SYS_mprotect, SYS_munmap, SYS_mremap, SYS_madvise, SYS_brk,
        SYS_epoll_pwait, SYS_epoll_ctl, SYS_epoll_create1, SYS_eventfd2,
        SYS_ppoll, SYS_futex, SYS_sched_yield, SYS_restart_syscall,
        SYS_clock_gettime, SYS_clock_getres, SYS_gettimeofday, SYS_nanosleep,
        SYS_clock_nanosleep, SYS_getrandom, SYS_getpid, SYS_gettid, SYS_tgkill,
        SYS_rt_sigreturn, SYS_rt_sigprocmask, SYS_rt_sigaction, SYS_sigaltstack,
        SYS_exit, SYS_exit_group,
        SYS_set_robust_list, SYS_rseq, SYS_sched_getaffinity},
       kAllow);
  // Threads, for the workers of a page, but no processes. What asks for a thread with
  // clone3 has its flags behind a pointer, out of reach here. libc falls back to clone.
  f.onNoBits(SYS_clone, 0, CLONE_THREAD, kTrap);
  f.on({SYS_clone}, kAllow);
  f.on({SYS_clone3}, fail(ENOSYS));
#ifdef __x86_64__
  f.on({SYS_epoll_wait, SYS_poll, SYS_time}, kAllow);
  f.on({SYS_open, SYS_access, SYS_stat, SYS_lstat, SYS_readlink}, fail(EACCES));
#endif
  // Libraries try these and carry on without. Landlock does not cover stat
  // calls, which would reveal whether a file exists.
  f.on({SYS_openat, SYS_faccessat, SYS_faccessat2, SYS_newfstatat, SYS_statx, SYS_readlinkat, SYS_ioctl,
        SYS_prctl},
       fail(EACCES));
  f.install(kTrap);
}

// For processes that load libraries of the system, whose needs are not known in
// full: forbids what no such library has a use for.
void forbidEscapes(Filter& f) {
  f.onBits(SYS_clone, 0,
           CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS |
               CLONE_NEWCGROUP,
           fail(EPERM));
  // Its flags are behind a pointer, out of reach here. libc falls back to clone.
  f.on({SYS_clone3}, fail(ENOSYS));
  f.on({SYS_execve, SYS_execveat, SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev,
        SYS_unshare, SYS_setns, SYS_mount, SYS_umount2, SYS_pivot_root, SYS_chroot,
        SYS_open_by_handle_at, SYS_bpf, SYS_perf_event_open, SYS_userfaultfd,
        SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register, SYS_keyctl, SYS_add_key,
        SYS_request_key, SYS_init_module, SYS_finit_module, SYS_delete_module, SYS_kexec_load,
        SYS_kexec_file_load, SYS_reboot, SYS_swapon, SYS_swapoff, SYS_pidfd_getfd},
       fail(EPERM));
}

void restrictGpu() {
  Filter f;
  f.onOther(SYS_socket, 0, {AF_UNIX}, fail(EAFNOSUPPORT));
  forbidEscapes(f);
  f.install(kAllow);
}

void restrictNetwork() {
  Filter f;
  // Netlink is to list the machine's own addresses. Unix sockets would give
  // access to D-Bus and the display server, and from there to everything the
  // user can do. Name resolution works without them, except for modules that ask
  // a local service, such as avahi for .local names.
  f.onOther(SYS_socket, 0, {AF_INET, AF_INET6, AF_NETLINK}, fail(EAFNOSUPPORT));
  f.on({SYS_listen, SYS_accept, SYS_accept4}, fail(EPERM));

  forbidEscapes(f);
  f.onNoBits(SYS_clone, 0, CLONE_THREAD, fail(EPERM));
#ifdef __x86_64__
  // Later systems have only the ones with more arguments, below.
  f.on({SYS_fork, SYS_vfork, SYS_chmod, SYS_chown, SYS_lchown, SYS_utime, SYS_utimes, SYS_futimesat,
        SYS_inotify_init},
       fail(EPERM));
#endif
  const auto self = static_cast<uint32_t>(::getpid());
  f.onOther(SYS_tgkill, 0, {self}, fail(EPERM));
  f.on({SYS_kill, SYS_tkill, SYS_rt_sigqueueinfo, SYS_rt_tgsigqueueinfo, SYS_pidfd_open,
        SYS_pidfd_send_signal, SYS_process_madvise, SYS_kcmp},
       fail(EPERM));

  // Code comes from files only, as Landlock allows. Loading a library maps it
  // executable from the start, and never writable.
  f.onBothBits(SYS_mmap, 2, PROT_EXEC, 3, MAP_ANONYMOUS, fail(EACCES));
  f.onBothBits(SYS_mmap, 2, PROT_EXEC, 2, PROT_WRITE, fail(EACCES));
  f.onBits(SYS_mprotect, 2, PROT_EXEC, fail(EACCES));
  f.onBits(SYS_pkey_mprotect, 2, PROT_EXEC, fail(EACCES));

  // Landlock does not cover changes to the attributes of files.
  f.on({SYS_fchmod, SYS_fchmodat, SYS_fchown, SYS_fchownat, SYS_utimensat, SYS_setxattr, SYS_lsetxattr,
        SYS_fsetxattr, SYS_removexattr, SYS_lremovexattr, SYS_fremovexattr},
       fail(EPERM));
  // An inherited terminal would accept input for the shell through an ioctl.
  f.onOther(SYS_ioctl, 1, {FIONBIO, FIONREAD, TIOCOUTQ, TCGETS, SIOCGIFINDEX, SIOCGIFNAME,
                           SIOCGIFCONF, SIOCGIFFLAGS, SIOCGIFADDR},
            fail(EPERM));
  f.on({SYS_inotify_init1, SYS_fanotify_init, SYS_open_tree, SYS_move_mount,
        SYS_fsopen, SYS_fsconfig, SYS_fsmount, SYS_fspick, SYS_mount_setattr, SYS_quotactl,
        SYS_syslog, SYS_acct, SYS_personality, SYS_shmget, SYS_shmat, SYS_shmctl, SYS_msgget,
        SYS_semget, SYS_mq_open},
       fail(EPERM));
  // Newer than what this list was made for.
  constexpr long kFirstUnknown = 450;
  f.onFrom(kFirstUnknown, fail(ENOSYS));
  f.install(kAllow);
}

void restrictFiles() {
  Filter f;
  f.onOther(SYS_socket, 0, {AF_UNIX}, fail(EAFNOSUPPORT));
  f.on({SYS_listen, SYS_accept, SYS_accept4}, fail(EPERM));
  forbidEscapes(f);
  f.onNoBits(SYS_clone, 0, CLONE_THREAD, fail(EPERM));
#ifdef __x86_64__
  f.on({SYS_fork, SYS_vfork}, fail(EPERM));
#endif
  f.install(kAllow);
}

}  // namespace

void ignoreLandlockForTests() { landlockIgnored = true; }

bool enter(Policy policy, const std::vector<std::string>& readable,
           const std::vector<std::string>& writable, Strictness strictness) {
  TWB_CHECK(::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) << std::strerror(errno);
  const long landlock = landlockVersion();
  const std::vector<Grant> grants = grantsFor(policy, readable, writable);
  // Landlock also forbids to mount anything. So the others can have their own
  // view only without it; else they stay in the one of the browser process.
  if (policy == Policy::Browser || (!landlock && policy != Policy::Files)) {
    if (const std::string reason = enterView(grants, policy == Policy::Gpu); !reason.empty()) {
      if (landlock && strictness == Strictness::Partial) {
        TWB_LOG(Info) << "sandbox runs without a mount namespace: " << reason;
      } else {
        TWB_LOG(Error) << "cannot create namespaces for the sandbox: " << reason
                       << ". The system may restrict unprivileged user namespaces."
                       << (landlock ? "" : " It has no Landlock either, so nothing would protect your files.");
        TWB_CHECK(policy == Policy::Browser);
        return false;
      }
    }
  }
  dropCapabilities();
  // Other processes of this user may not attach to or inspect this one. The browser
  // process stays open to debuggers, as it handles no content of pages itself. The portals of the
  // desktop have to find out about the files process.
  if (policy != Policy::Browser && policy != Policy::Files) {
    TWB_CHECK(::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0) << std::strerror(errno);
  }
  if (landlock) enterLandlock(policy, grants, landlock);
  switch (policy) {
    case Policy::Renderer:
      restrictRenderer();
      break;
    case Policy::Gpu:
      restrictGpu();
      break;
    case Policy::Network:
      restrictNetwork();
      break;
    case Policy::Files:
      restrictFiles();
      break;
    case Policy::Browser:
      break;
  }
  return true;
}

void forbidConnections() {
  Filter f;
  f.on({SYS_socket, SYS_connect, SYS_bind, SYS_listen, SYS_accept, SYS_accept4}, fail(EACCES));
  f.installForAll(kAllow);
}

}  // namespace twb::sandbox
