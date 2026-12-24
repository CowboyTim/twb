#include "sandbox/view.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <system_error>

#include "base/log.h"
#include "base/unique_fd.h"

namespace twb::sandbox {
namespace {

// Where the new root is put together. Any directory would do, as this hides it
// only until the new root takes the place of the old one.
const std::string kStage = "/usr";

bool writeFile(const char* path, const char* text) {
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const size_t size = std::strlen(text);
  const bool ok = ::write(fd, text, size) == static_cast<ssize_t>(size);
  ::close(fd);
  return ok;
}

// Whoever has the right for it, such as a process that launch() has isolated,
// needs no further user namespace.
bool newMountNamespace() {
  if (::unshare(CLONE_NEWNS) == 0) return true;
  if (errno != EPERM) return false;
  const IdMaps maps;
  return ::unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0 && mapIds(maps);
}

bool stageRoot() {
  // What happens here stays here, but disks that are removed go here, too.
  return ::mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) == 0 &&
         ::mount("twb", kStage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=755,size=1m") == 0;
}

// Some systems allow the namespaces, but then nothing in them. That cannot be
// undone, so another process finds out.
std::string whyNot() {
  const pid_t pid = ::fork();
  if (pid == 0) ::_exit(newMountNamespace() && stageRoot() ? 0 : errno ? errno : EPERM);
  int status = 0;
  if (pid < 0 || ::waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return "cannot start a process";
  return WEXITSTATUS(status) ? std::strerror(WEXITSTATUS(status)) : "";
}

bool isWithin(const std::string& path, const std::string& directory) {
  return path == directory || directory == "/" ||
         (path.starts_with(directory) && path[directory.size()] == '/');
}

void makeParents(const std::string& path) {
  for (size_t i = path.find('/', kStage.size() + 1); i != std::string::npos; i = path.find('/', i + 1)) {
    ::mkdir(path.substr(0, i).c_str(), 0755);  // may exist
  }
}

struct Mount {
  std::string path;
  bool isDirectory;
  UniqueFd tree;
};

// A copy of the mounts at this place that is not anywhere yet.
UniqueFd copyTree(const std::string& path, unsigned rights) {
  UniqueFd tree(::open_tree(AT_FDCWD, path.c_str(), OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_RECURSIVE));
  TWB_CHECK(tree) << path << ": " << std::strerror(errno);
  mount_attr attr{};
  attr.attr_set = MOUNT_ATTR_NOSUID;
  if (!(rights & kWrite)) attr.attr_set |= MOUNT_ATTR_RDONLY;
  if (!(rights & kExecute)) attr.attr_set |= MOUNT_ATTR_NOEXEC;
  if (!(rights & kDevice)) attr.attr_set |= MOUNT_ATTR_NODEV;
  TWB_CHECK(::mount_setattr(tree.get(), "", AT_EMPTY_PATH | AT_RECURSIVE, &attr, sizeof attr) == 0)
      << path << ": " << std::strerror(errno);
  return tree;
}

}  // namespace

std::string enterView(const std::vector<Grant>& grants, bool ownProc) {
  if (std::string reason = whyNot(); !reason.empty()) return reason;
  std::error_code error;
  const std::string workingDirectory = std::filesystem::current_path(error).string();
  TWB_CHECK(newMountNamespace()) << std::strerror(errno);

  std::map<std::string, unsigned> wanted;  // directories before what is in them
  std::map<std::string, std::string> links;
  for (const Grant& g : grants) {
    const auto real = std::filesystem::canonical(g.path, error);
    if (error) continue;
    wanted[real.string()] |= g.rights;
    std::string path = std::filesystem::path(g.path).lexically_normal().string();
    if (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path != real) links[path] = real.string();
  }
  std::vector<Mount> mounts;
  std::vector<std::pair<std::string, unsigned>> placed;
  for (const auto& [path, rights] : wanted) {
    // The innermost of those around it decides.
    const auto around = std::find_if(placed.rbegin(), placed.rend(),
                                     [&, &p = path](const auto& other) { return isWithin(p, other.first); });
    unsigned all = rights;
    if (around != placed.rend()) {
      if ((around->second & rights) == rights) continue;
      all |= around->second & ~kExecute;  // rights add up, but nobody writes programs
      if ((all & kExecute) && (all & kWrite)) all = rights;
    }
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) continue;
    mounts.push_back({path, S_ISDIR(info.st_mode), copyTree(path, all)});
    placed.emplace_back(path, all);
  }

  TWB_CHECK(stageRoot()) << std::strerror(errno);
  for (const Mount& m : mounts) {
    const std::string at = kStage + m.path;
    makeParents(at);
    if (m.isDirectory) {
      ::mkdir(at.c_str(), 0755);
    } else {
      UniqueFd(::open(at.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644));
    }
    TWB_CHECK(::move_mount(m.tree.get(), "", AT_FDCWD, at.c_str(), MOVE_MOUNT_F_EMPTY_PATH) == 0)
        << m.path << ": " << std::strerror(errno);
  }
  if (ownProc) {
    const std::string at = kStage + "/proc";
    ::mkdir(at.c_str(), 0755);
    TWB_CHECK(::mount("proc", at.c_str(), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) == 0)
        << std::strerror(errno);
  }
  // Last, so that nothing above goes through them. If one exists, a mount has it.
  for (const auto& [path, target] : links) {
    makeParents(kStage + path);
    [[maybe_unused]] const int r = ::symlink(target.c_str(), (kStage + path).c_str());
  }

  // Both roots end up in the same place, the old one on top; then it goes.
  TWB_CHECK(::chdir(kStage.c_str()) == 0 && ::syscall(SYS_pivot_root, ".", ".") == 0 &&
            ::umount2(".", MNT_DETACH) == 0 && ::chdir("/") == 0)
      << std::strerror(errno);
  mount_attr readOnly{};
  readOnly.attr_set = MOUNT_ATTR_RDONLY;
  TWB_CHECK(::mount_setattr(AT_FDCWD, "/", 0, &readOnly, sizeof readOnly) == 0) << std::strerror(errno);
  // It may not exist any more.
  [[maybe_unused]] const int r = ::chdir(workingDirectory.c_str());
  return "";
}

void dropCapabilities() {
  ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
  for (int c = 0; ::prctl(PR_CAPBSET_READ, c, 0, 0, 0) >= 0; ++c) {
    ::prctl(PR_CAPBSET_DROP, c, 0, 0, 0);  // refused if there are none anyway
  }
  __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct none[2]{};
  TWB_CHECK(::syscall(SYS_capset, &header, none) == 0) << std::strerror(errno);
}

IdMaps::IdMaps() {
  std::snprintf(uid, sizeof uid, "%u %u 1", ::geteuid(), ::geteuid());
  std::snprintf(gid, sizeof gid, "%u %u 1", ::getegid(), ::getegid());
}

bool mapIds(const IdMaps& maps) {
  return writeFile("/proc/self/uid_map", maps.uid) && writeFile("/proc/self/setgroups", "deny") &&
         writeFile("/proc/self/gid_map", maps.gid);
}

void keepCapabilities() {
  __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct data[2]{};
  if (::syscall(SYS_capget, &header, data) != 0) return;
  data[0].inheritable |= 1u << CAP_SYS_ADMIN;
  ::syscall(SYS_capset, &header, data);
  ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_SYS_ADMIN, 0, 0);
}

}  // namespace twb::sandbox
