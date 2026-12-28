#include "storage/body_files.h"

#include <sys/random.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <unordered_set>
#include <system_error>

#include "base/log.h"
#include "storage/file.h"

namespace twb::storage {
namespace {

constexpr size_t kHexDigits = 32;

bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// Random hex digits, from the kernel.
std::string randomHex() {
  uint8_t bytes[kHexDigits / 2];
  for (size_t at = 0; at < sizeof bytes;) {
    const ssize_t n = ::getrandom(bytes + at, sizeof bytes - at, 0);
    if (n < 0 && errno == EINTR) continue;
    TWB_CHECK(n > 0);
    at += static_cast<size_t>(n);
  }
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string hex;
  for (const uint8_t b : bytes) {
    hex += kDigits[b >> 4];
    hex += kDigits[b & 15];
  }
  return hex;
}

}  // namespace

BodyFiles::BodyFiles(std::string directory, std::string base) : directory_(std::move(directory)), base_(std::move(base)) {}

// A name of this base: "<base>.<32 hex>". Anything else is not ours, whatever it is called.
bool BodyFiles::isOwn(const std::string& name) const {
  if (name.size() != base_.size() + 1 + kHexDigits || !name.starts_with(base_) || name[base_.size()] != '.') return false;
  for (size_t i = base_.size() + 1; i < name.size(); ++i) {
    if (!isHex(name[i])) return false;
  }
  return true;
}

std::string BodyFiles::write(std::string_view body) {
  if (inMemory()) {
    std::string name;
    do {
      name = randomHex();
    } while (memory_.count(name));
    memory_[name] = std::string(body);
    return name;
  }
  if (!makeDirectory(directory_)) return "";
  std::string name;
  do {
    name = base_ + "." + randomHex();
  } while (std::filesystem::exists(pathOf(name)));
  if (!replaceFile(pathOf(name), body)) return "";
  return name;
}

std::optional<std::string> BodyFiles::read(const std::string& name) const {
  if (inMemory()) {
    const auto it = memory_.find(name);
    if (it == memory_.end()) return std::nullopt;
    return it->second;
  }
  if (!isOwn(name)) return std::nullopt;
  return readFile(pathOf(name));
}

std::optional<uint64_t> BodyFiles::size(const std::string& name) const {
  if (inMemory()) {
    const auto it = memory_.find(name);
    if (it == memory_.end()) return std::nullopt;
    return it->second.size();
  }
  if (!isOwn(name)) return std::nullopt;
  std::error_code error;
  const auto bytes = std::filesystem::file_size(pathOf(name), error);
  if (error) return std::nullopt;
  return bytes;
}

void BodyFiles::remove(const std::string& name) {
  if (inMemory()) {
    memory_.erase(name);
    return;
  }
  if (!isOwn(name)) return;
  std::error_code error;
  std::filesystem::remove(pathOf(name), error);
}

void BodyFiles::sweep(const std::unordered_set<std::string>& named) {
  if (inMemory()) return;
  std::error_code error;
  if (!std::filesystem::is_directory(directory_, error)) return;
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (!isOwn(name) || named.contains(name)) continue;
    std::filesystem::remove(it->path(), error);
    error.clear();
  }
}

void BodyFiles::clear() {
  if (inMemory()) {
    memory_.clear();
    return;
  }
  std::error_code error;
  std::vector<std::filesystem::path> files;
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    if (isOwn(it->path().filename().string())) files.push_back(it->path());
  }
  for (const auto& file : files) std::filesystem::remove(file, error);
}

}  // namespace twb::storage
