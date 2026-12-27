#include "base/content.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <utility>

namespace twb {

std::shared_ptr<const Content::File> Content::File::of(UniqueFd fd) {
  struct stat s {};
  if (!fd || ::fstat(fd.get(), &s) != 0 || !S_ISREG(s.st_mode)) return nullptr;
  return std::make_shared<const File>(File{std::move(fd), static_cast<uint64_t>(s.st_size), s.st_mtim.tv_sec, s.st_mtim.tv_nsec});
}

bool Content::File::isUnchanged() const {
  struct stat s {};
  return ::fstat(fd.get(), &s) == 0 && static_cast<uint64_t>(s.st_size) == size && s.st_mtim.tv_sec == modified && s.st_mtim.tv_nsec == modifiedNs;
}

Content::Content(std::shared_ptr<const std::string> bytes) {
  const uint64_t size = bytes ? bytes->size() : 0;
  add({std::move(bytes), nullptr, 0, size});
}

Content::Content(std::shared_ptr<const File> file) {
  const uint64_t size = file ? file->size : 0;
  add({nullptr, std::move(file), 0, size});
}

void Content::add(Part p) {
  if (p.size == 0 || p.size > std::numeric_limits<uint64_t>::max() - size_) return;
  size_ += p.size;
  parts_.push_back(std::move(p));
}

uint64_t Content::sizeInMemory() const {
  uint64_t size = 0;
  for (const Part& p : parts_) size += p.bytes ? p.size : 0;
  return size;
}

Content Content::slice(uint64_t from, uint64_t size) const {
  Content out;
  for (const Part& p : parts_) {
    if (size == 0) break;
    if (from >= p.size) {
      from -= p.size;
      continue;
    }
    Part piece = p;
    piece.from += from;
    piece.size = std::min(p.size - from, size);
    size -= piece.size;
    from = 0;
    out.add(std::move(piece));
  }
  return out;
}

void Content::append(const Content& more) {
  // The list may be our own.
  for (size_t i = 0, count = more.parts_.size(); i < count; ++i) add(Part(more.parts_[i]));
}

std::optional<size_t> Content::read(uint64_t from, std::span<char> out) const {
  size_t done = 0;
  for (const Part& p : parts_) {
    if (done == out.size()) break;
    if (from >= p.size) {
      from -= p.size;
      continue;
    }
    const auto count = static_cast<size_t>(std::min<uint64_t>(p.size - from, out.size() - done));
    if (p.bytes) {
      std::memcpy(out.data() + done, p.bytes->data() + p.from + from, count);
    } else {
      for (size_t got = 0; got < count;) {
        const ssize_t n = ::pread(p.file->fd.get(), out.data() + done + got, count - got, static_cast<off_t>(p.from + from + got));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return std::nullopt;
        got += static_cast<size_t>(n);
      }
      if (!p.file->isUnchanged()) return std::nullopt;
    }
    done += count;
    from = 0;
  }
  return done;
}

std::shared_ptr<const std::string> Content::all(uint64_t limit) const {
  if (size_ > limit) return nullptr;
  if (parts_.size() == 1 && parts_[0].bytes && parts_[0].size == parts_[0].bytes->size()) return parts_[0].bytes;
  std::string out(static_cast<size_t>(size_), '\0');
  if (const auto n = read(0, out); !n || *n != size_) return nullptr;
  return std::make_shared<const std::string>(std::move(out));
}

}  // namespace twb
