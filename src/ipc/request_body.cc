#include "ipc/request_body.h"

#include <fcntl.h>

#include <algorithm>
#include <map>
#include <utility>

namespace twb::ipc {
namespace {
// Such that they fit into a message with everything else.
constexpr size_t kMaxFiles = 64, kMaxPieces = 1000;
}  // namespace

std::optional<RequestBody> RequestBody::of(const Content& content) {
  // Many files are small ones, which can be copied.
  std::map<const Content::File*, uint64_t> sizes;
  for (const Content::Part& p : content.parts()) {
    if (p.file) sizes[p.file.get()] += p.size;
  }
  std::vector<std::pair<uint64_t, const Content::File*>> largest;
  for (const auto& [file, size] : sizes) largest.emplace_back(size, file);
  std::sort(largest.rbegin(), largest.rend());
  if (largest.size() > kMaxFiles) largest.resize(kMaxFiles);

  RequestBody out;
  std::map<const Content::File*, uint32_t> numbers;
  for (const auto& [size, file] : largest) {
    UniqueFd copy(::fcntl(file->fd.get(), F_DUPFD_CLOEXEC, 0));
    if (!copy || !file->isUnchanged()) return std::nullopt;
    out.files.push_back(std::move(copy));
    numbers.emplace(file, static_cast<uint32_t>(out.files.size()));
  }
  std::string bytes;
  uint64_t at = 0;
  for (const Content::Part& p : content.parts()) {
    const auto known = numbers.find(p.file.get());
    Piece piece{0, p.from, p.size};
    if (known != numbers.end()) {
      piece.file = known->second;
    } else {
      piece.from = bytes.size();
      if (p.size > kMaxRequestBody - bytes.size()) return std::nullopt;
      if (p.bytes) {
        bytes.append(*p.bytes, static_cast<size_t>(p.from), static_cast<size_t>(p.size));
      } else {
        const auto copy = content.slice(at, p.size).all(kMaxRequestBody);
        if (!copy) return std::nullopt;
        bytes += *copy;
      }
    }
    at += p.size;
    if (!out.pieces.empty() && out.pieces.back().file == piece.file && out.pieces.back().from + out.pieces.back().size == piece.from) {
      out.pieces.back().size += piece.size;
    } else {
      out.pieces.push_back(piece);
    }
  }
  if (out.pieces.size() > kMaxPieces) return std::nullopt;
  if (!bytes.empty()) out.bytes.push_back(SharedBlob::create({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}));
  return out;
}

std::optional<Content> RequestBody::take() {
  if (bytes.size() > 1 || pieces.size() > kMaxPieces) return std::nullopt;
  std::vector<Content> sources(1);
  if (!bytes.empty()) {
    const auto map = bytes[0].map(kMaxRequestBody);
    if (!map) return std::nullopt;
    sources[0] = Content(std::string(map->bytes().begin(), map->bytes().end()));
  }
  for (UniqueFd& fd : files) {
    auto file = Content::File::of(std::move(fd));
    if (!file) return std::nullopt;
    sources.emplace_back(std::move(file));
  }
  Content out;
  for (const Piece& p : pieces) {
    if (p.file >= sources.size()) return std::nullopt;
    const Content part = sources[p.file].slice(p.from, p.size);
    if (part.size() != p.size) return std::nullopt;
    out.append(part);
  }
  return out;
}

}  // namespace twb::ipc
