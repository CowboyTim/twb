#include "browser/site_storage.h"

#include <filesystem>
#include <system_error>
#include <vector>

#include "base/log.h"
#include "ipc/messages.h"
#include "storage/file.h"
#include "url/url.h"

namespace twb::browser {
namespace {

constexpr std::string_view kSuffix = ".log";

}  // namespace

// ---- One area ----

StorageArea::StorageArea(std::string path) : path_(std::move(path)) {
  std::error_code error;
  // Only asking for something leaves no trace.
  if (!path_.empty() && std::filesystem::exists(path_, error)) openLog();
}

void StorageArea::openLog() {
  if (log_ || hasFailed_ || path_.empty()) return;
  log_ = storage::RecordLog::open(
      path_,
      [this](std::string_view key, std::optional<std::string_view> value) {
        const std::string k(key);
        if (const auto it = items_.find(k); it != items_.end()) {
          size_ -= k.size() + it->second.size();
          items_.erase(it);
        }
        // The limit holds for damaged files, too.
        if (!value || size_ + k.size() + value->size() > ipc::kMaxStorage) return;
        size_ += k.size() + value->size();
        items_.emplace(k, *value);
      },
      [this](const storage::RecordLog::Put& put) {
        for (const auto& [k, v] : items_) put(k, v);
      });
  hasFailed_ = !log_;
}

ipc::SharedBlob StorageArea::contents() const {
  std::vector<ipc::StorageItem> all;
  all.reserve(items_.size());
  for (const auto& [k, v] : items_) all.push_back({k, v});
  return ipc::SharedBlob::create(ipc::encode(all));
}

const std::string* StorageArea::find(const std::string& key) const {
  const auto it = items_.find(key);
  return it == items_.end() ? nullptr : &it->second;
}

bool StorageArea::set(const std::string& key, std::string value) {
  const std::string* old = find(key);
  const size_t size = size_ - (old ? key.size() + old->size() : 0) + key.size() + value.size();
  if (size > ipc::kMaxStorage) return false;
  openLog();  // before the change, as this reads the file
  size_ = size;
  std::string& kept = items_[key];
  kept = std::move(value);
  if (log_) log_->put(key, kept);
  return true;
}

void StorageArea::remove(const std::string& key) {
  const auto it = items_.find(key);
  if (it == items_.end()) return;
  size_ -= key.size() + it->second.size();
  items_.erase(it);
  if (log_) log_->erase(key);
}

void StorageArea::clear() {
  items_.clear();
  size_ = 0;
  // The file's name says where the user has been, so it goes too.
  log_ = nullptr;
  std::error_code error;
  if (!path_.empty()) std::filesystem::remove(path_, error);
}

// ---- All of them ----

std::string SiteStorage::fileNameFor(const std::string& origin) {
  const auto url = url::Url::parse(origin);
  if (!url || !url->isHttp() || url->host().empty()) return "";
  // A host has no slashes, and what surrounds it keeps it from being "..".
  std::string name = url->scheme() + "_" + std::to_string(url->effectivePort()) + "_" + url->host() + std::string(kSuffix);
  if (name.size() > 240 || name.find('/') != std::string::npos || name.find('\0') != std::string::npos) return "";
  return name;
}

std::shared_ptr<StorageArea> SiteStorage::area(const std::string& origin) {
  if (const auto it = open_.find(origin); it != open_.end()) {
    if (auto area = it->second.lock()) return area;
  }
  std::erase_if(open_, [](const auto& entry) { return entry.second.expired(); });
  const std::string name = directory_.empty() ? "" : fileNameFor(origin);
  const auto area = std::make_shared<StorageArea>(name.empty() ? "" : directory_ + "/" + name);
  open_[origin] = area;
  if (name.empty()) inMemory_[origin] = area;
  return area;
}

void SiteStorage::clear() {
  for (const auto& [origin, weak] : open_) {
    if (const auto area = weak.lock()) area->clear();
  }
  if (directory_.empty()) return;
  std::error_code error;
  std::vector<std::filesystem::path> files;
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    files.push_back(it->path());
  }
  for (const auto& file : files) {
    if (!std::filesystem::remove(file, error)) {
      TWB_LOG(Error) << "cannot delete " << file.string();
    }
  }
}

}  // namespace twb::browser
