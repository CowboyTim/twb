#include "storage/record_log.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include "base/log.h"
#include "storage/file.h"

namespace twb::storage {
namespace {

// The file starts with this. Then come records: the length of the payload, its
// checksum (32 bits each, little endian) and the payload: a byte for what to do,
// the length of the key, the key and the value.
constexpr std::string_view kMagic = "TWB log 1\n";
constexpr size_t kHeader = 8;
constexpr char kPut = 1, kErase = 2;
constexpr size_t kMinCompaction = 256 * 1024;
constexpr size_t kMaxRecord = 64u << 20;

std::span<const uint8_t> bytesOf(std::string_view s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

void putNumber(std::string& out, size_t n) {
  for (int shift = 0; shift < 32; shift += 8) out += static_cast<char>(n >> shift & 0xFF);
}
uint32_t numberAt(std::string_view s) {
  uint32_t n = 0;
  for (size_t i = 0; i < 4; ++i) n |= uint32_t{static_cast<uint8_t>(s[i])} << (8 * i);
  return n;
}

std::string encodeRecord(char what, std::string_view key, std::string_view value) {
  std::string payload(1, what);
  putNumber(payload, key.size());
  payload += key;
  payload += value;
  TWB_CHECK(payload.size() <= kMaxRecord);
  std::string out;
  putNumber(out, payload.size());
  putNumber(out, crc32(bytesOf(payload)));
  return out + payload;
}

// Returns how much of the content is valid.
size_t replay(std::string_view all, const RecordLog::Apply& apply) {
  if (!all.starts_with(kMagic)) return 0;
  size_t at = kMagic.size();
  while (all.size() - at >= kHeader) {
    const size_t size = numberAt(all.substr(at));
    if (size < 5 || size > all.size() - at - kHeader) break;
    const std::string_view payload = all.substr(at + kHeader, size);
    if (crc32(bytesOf(payload)) != numberAt(all.substr(at + 4))) break;
    const size_t keySize = numberAt(payload.substr(1));
    if (keySize > size - 5) break;
    const std::string_view key = payload.substr(5, keySize);
    if (payload[0] == kPut) {
      apply(key, payload.substr(5 + keySize));
    } else if (payload[0] == kErase) {
      apply(key, std::nullopt);
    } else {
      break;
    }
    at += kHeader + size;
  }
  return at;
}

}  // namespace

std::unique_ptr<RecordLog> RecordLog::open(std::string path, const Apply& apply, Snapshot snapshot) {
  std::unique_ptr<RecordLog> log(new RecordLog(std::move(path), std::move(snapshot)));
  const auto content = readFile(log->path_);
  if (!content && errno != ENOENT) {
    TWB_LOG(Error) << "cannot read " << log->path_ << ": " << std::strerror(errno);
    return nullptr;
  }
  if (content && !content->empty() && !content->starts_with(kMagic)) {
    TWB_LOG(Error) << log->path_ << " is in an unknown format; keeping it as .unknown";
    ::rename(log->path_.c_str(), (log->path_ + ".unknown").c_str());
  }
  const size_t valid = content ? replay(*content, apply) : 0;
  if (content && valid < content->size()) {
    TWB_LOG(Warning) << log->path_ << ": dropped " << content->size() - valid << " damaged bytes";
  }
  log->size_ = log->compactedSize_ = valid;
  if (valid == 0) {
    log->compact();
  } else {
    log->file_.reset(::open(log->path_.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
    if (log->file_ && valid < content->size() && ::ftruncate(log->file_.get(), static_cast<off_t>(valid)) != 0) {
      log->file_.reset();
    }
  }
  if (!log->file_) {
    TWB_LOG(Error) << "cannot write " << log->path_ << ": " << std::strerror(errno);
    return nullptr;
  }
  return log;
}

RecordLog::~RecordLog() {
  if (file_) ::fdatasync(file_.get());
}

bool RecordLog::put(std::string_view key, std::string_view value) { return append(encodeRecord(kPut, key, value)); }
bool RecordLog::erase(std::string_view key) { return append(encodeRecord(kErase, key, {})); }

bool RecordLog::append(const std::string& record) {
  if (!file_) return false;
  // A compaction writes the map, which the owner has already changed: the record is in it, or it is not written.
  if (size_ + record.size() > std::max(kMinCompaction, 2 * compactedSize_)) return compact() && static_cast<bool>(file_);
  if (writeAll(file_.get(), bytesOf(record))) {
    size_ += record.size();
    return true;
  }
  TWB_LOG(Error) << "cannot write " << path_ << ": " << std::strerror(errno);
  // Half a record would make the ones after it unreadable.
  if (::ftruncate(file_.get(), static_cast<off_t>(size_)) != 0) file_.reset();
  return false;
}

void RecordLog::sync() {
  if (file_) ::fdatasync(file_.get());
}

bool RecordLog::compact() {
  std::string all(kMagic);
  snapshot_([&](std::string_view key, std::string_view value) { all += encodeRecord(kPut, key, value); });
  const bool replaced = replaceFile(path_, all);
  if (replaced) {
    file_.reset(::open(path_.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC));
    size_ = all.size();
  }
  // If it failed, do not try again for every change to come.
  compactedSize_ = std::max(size_, all.size());
  return replaced;
}

}  // namespace twb::storage
