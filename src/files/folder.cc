#include "files/folder.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "files/names.h"
#include "storage/file.h"

namespace twb::files {
namespace {

constexpr int kMaxNumber = 1000;
constexpr char kPart[] = ".part";

bool exists(const std::string& path) {
  struct stat s {};
  return ::lstat(path.c_str(), &s) == 0;
}

std::string reason() { return errno == ENOSPC || errno == EDQUOT ? "the disk is full" : std::strerror(errno); }

// Does not replace anything.
bool renameTo(const std::string& from, const std::string& to) {
  if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
  if (errno != EINVAL && errno != ENOSYS) return false;
  // This file system cannot do it at once.
  if (exists(to)) return errno = EEXIST, false;
  return ::rename(from.c_str(), to.c_str()) == 0;
}

}  // namespace

Folder::~Folder() {
  for (const auto& [id, item] : items_) {
    if (!item.isDone) ::unlink(path(item.name + kPart).c_str());
  }
}

std::variant<Folder::File, Folder::Problem> Folder::create(uint32_t id, const std::string& name) {
  if (path_.empty()) return Problem{"there is no folder for downloads"};
  if (items_.contains(id)) return Problem{"it exists already"};
  const std::string wanted = safeFileName(name);
  for (int i = 0; i < kMaxNumber; ++i) {
    const std::string candidate = numbered(wanted, i);
    if (exists(path(candidate))) continue;
    UniqueFd fd(::open(path(candidate + kPart).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666));
    if (!fd) {
      if (errno == EEXIST) continue;
      return Problem{reason()};
    }
    UniqueFd ours(::fcntl(fd.get(), F_DUPFD_CLOEXEC, 0));
    items_.emplace(id, Item{wanted, candidate, std::move(ours)});
    return File{std::move(fd), candidate};
  }
  return Problem{"there are too many files of this name"};
}

std::string Folder::write(uint32_t id, std::span<const uint8_t> bytes) {
  const auto it = items_.find(id);
  if (it == items_.end() || it->second.isDone) return "it does not exist";
  if (storage::writeAll(it->second.fd.get(), bytes)) return "";
  const std::string why = reason();
  discard(id);
  return why;
}

std::string Folder::finish(uint32_t id, std::string& name) {
  const auto it = items_.find(id);
  if (it == items_.end() || it->second.isDone) return "it does not exist";
  Item& item = it->second;
  item.fd.reset();
  const std::string part = path(item.name + kPart);
  for (int i = 0; i <= kMaxNumber; ++i) {
    // Something else may have taken the name in the meantime.
    const std::string candidate = i == 0 ? item.name : numbered(item.wanted, i);
    if (renameTo(part, path(candidate))) {
      name = item.name = candidate;
      item.isDone = true;
      return "";
    }
    if (errno != EEXIST) break;
  }
  const std::string why = reason();
  discard(id);
  return why;
}

void Folder::discard(uint32_t id) {
  const auto it = items_.find(id);
  if (it == items_.end() || it->second.isDone) return;
  ::unlink(path(it->second.name + kPart).c_str());
  items_.erase(it);
}

std::string Folder::pathOf(uint32_t id) const {
  const auto it = items_.find(id);
  return it != items_.end() && it->second.isDone ? path(it->second.name) : "";
}

}  // namespace twb::files
