#include "sandbox/sandbox.h"

#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "base/log.h"
#include "base/unique_fd.h"

#ifndef __x86_64__
#error "The seccomp filters are written for x86-64."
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

constexpr uint64_t kRead = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
                           LANDLOCK_ACCESS_FS_EXECUTE;  // execute: to load libraries
constexpr uint64_t kReadWrite = kRead | LANDLOCK_ACCESS_FS_WRITE_FILE |
                                LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REMOVE_FILE |
                                LANDLOCK_ACCESS_FS_TRUNCATE | kIoctlDev;

void allowPath(int ruleset, const std::string& path, uint64_t access) {
  const UniqueFd fd(::open(path.c_str(), O_PATH | O_CLOEXEC));
  if (!fd) return;  // absent on this system
  landlock_path_beneath_attr rule{access, fd.get()};
  if (::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0) return;
  // Rights that apply to directories only are refused for a single file.
  rule.allowed_access &= LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE;
  TWB_CHECK(::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0)
      << path << ": " << std::strerror(errno);
}

void restrictFiles(Policy policy) {
  const long abi = ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
  TWB_CHECK(abi >= 1) << "the sandbox needs Landlock (Linux 5.13 or later, enabled at boot)";

  RulesetAttr attr{};
  attr.fs = (1ull << 13) - 1;
  if (abi >= 2) attr.fs |= LANDLOCK_ACCESS_FS_REFER;
  if (abi >= 3) attr.fs |= LANDLOCK_ACCESS_FS_TRUNCATE;
  if (abi >= 4) attr.net = LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP;
  if (abi >= 5) attr.fs |= kIoctlDev;
  if (abi >= 6) {
    attr.scoped = kScopeSignals;
    // X11 clients connect to an abstract socket, and libxcb does not go on to
    // the socket file if that is denied.
    const bool usesX11 = policy == Policy::Gpu && std::getenv("DISPLAY");
    if (!usesX11) attr.scoped |= kScopeAbstractSockets;
  }
  const UniqueFd ruleset(
      static_cast<int>(::syscall(SYS_landlock_create_ruleset, &attr, sizeof attr, 0)));
  TWB_CHECK(ruleset) << std::strerror(errno);

  if (policy == Policy::Gpu) {
    // Notably absent: /home, /root and /var.
    for (const char* path : {"/usr", "/lib", "/lib64", "/opt", "/etc", "/sys", "/proc"}) {
      allowPath(ruleset.get(), path, kRead & attr.fs);
    }
    for (const char* path : {"/dev/dri", "/dev/shm", "/dev/null", "/dev/zero", "/dev/nvidiactl",
                             "/dev/nvidia0", "/dev/nvidia-modeset", "/dev/nvidia-uvm", "/dev/udmabuf"}) {
      allowPath(ruleset.get(), path, kReadWrite & attr.fs);
    }
    // Display server sockets; connecting needs no file rights, but listing
    // and the X authority file do.
    if (const char* dir = std::getenv("XDG_RUNTIME_DIR")) {
      allowPath(ruleset.get(), dir, kRead & attr.fs);
    }
    if (const char* file = std::getenv("XAUTHORITY")) {
      allowPath(ruleset.get(), file, kRead & attr.fs);
    } else if (const char* home = std::getenv("HOME")) {
      allowPath(ruleset.get(), std::string(home) + "/.Xauthority", kRead & attr.fs);
    }
  }
  TWB_CHECK(::syscall(SYS_landlock_restrict_self, ruleset.get(), 0) == 0) << std::strerror(errno);
}

// ---- seccomp: system calls ----

// Builds a filter as a flat list of "if this call, then" blocks.
class Filter {
 public:
  Filter() {
    load(offsetof(seccomp_data, arch));
    // Other architectures number their system calls differently.
    ifNot(AUDIT_ARCH_X86_64, SECCOMP_RET_KILL_PROCESS);
    load(offsetof(seccomp_data, nr));
    code_.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1));  // x32 calls
    ret(SECCOMP_RET_KILL_PROCESS);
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
        SYS_epoll_wait, SYS_epoll_pwait, SYS_epoll_ctl, SYS_epoll_create1, SYS_eventfd2,
        SYS_poll, SYS_ppoll, SYS_futex, SYS_sched_yield, SYS_restart_syscall,
        SYS_clock_gettime, SYS_clock_getres, SYS_gettimeofday, SYS_time, SYS_nanosleep,
        SYS_clock_nanosleep, SYS_getrandom, SYS_getpid, SYS_gettid, SYS_tgkill,
        SYS_rt_sigreturn, SYS_rt_sigprocmask, SYS_rt_sigaction, SYS_sigaltstack,
        SYS_exit, SYS_exit_group},
       kAllow);
  // Libraries try these and carry on without. Landlock does not cover stat
  // calls, which would reveal whether a file exists.
  f.on({SYS_open, SYS_openat, SYS_access, SYS_faccessat, SYS_faccessat2, SYS_stat, SYS_lstat,
        SYS_newfstatat, SYS_statx, SYS_readlink, SYS_readlinkat, SYS_ioctl, SYS_prctl},
       fail(EACCES));
  f.install(kTrap);
}

void restrictGpu() {
  Filter f;
  f.onOther(SYS_socket, 0, {AF_UNIX}, fail(EAFNOSUPPORT));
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
  f.install(kAllow);
}

}  // namespace

void enter(Policy policy) {
  TWB_CHECK(::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) << std::strerror(errno);
  // Other processes of this user may not attach to or inspect this one.
  TWB_CHECK(::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0) << std::strerror(errno);
  restrictFiles(policy);
  if (policy == Policy::Renderer) {
    restrictRenderer();
  } else {
    restrictGpu();
  }
}

}  // namespace twb::sandbox
