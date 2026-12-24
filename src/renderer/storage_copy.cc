#include "renderer/storage_copy.h"

#include <cstring>

#include "base/log.h"

namespace twb::renderer {
namespace {

// What it takes to send all of it, with some room for the lengths.
constexpr size_t kMaxEncoded = ipc::kMaxStorage * 2 + (1u << 20);

size_t sizeOf(const std::u16string& key, const std::u16string& value) { return (key.size() + value.size()) * 2; }

}  // namespace

std::string bytesOf(const std::u16string& s) {
  return std::string(reinterpret_cast<const char*>(s.data()), s.size() * 2);
}

std::optional<std::u16string> textOf(const std::string& bytes) {
  if (bytes.size() % 2 != 0) return std::nullopt;
  std::u16string out(bytes.size() / 2, u'\0');
  if (!bytes.empty()) std::memcpy(out.data(), bytes.data(), bytes.size());
  return out;
}

void StorageCopy::ensureLoaded() {
  if (isLoaded_) return;
  isLoaded_ = true;
  const auto contents = load_();
  const auto map = contents ? contents->items.map(kMaxEncoded) : std::nullopt;
  const auto items = map ? ipc::decode<std::vector<ipc::StorageItem>>(map->bytes()) : std::nullopt;
  if (!items) {
    TWB_LOG(Warning) << "there is no storage";
    return;
  }
  version_ = contents->version;
  for (const ipc::StorageItem& i : *items) {
    auto key = textOf(i.key), value = textOf(i.value);
    if (!key || !value) continue;
    size_ += sizeOf(*key, *value);
    items_.emplace(std::move(*key), std::move(*value));
  }
}

void StorageCopy::reload() {
  // Own changes on their way arrive there before the question does.
  items_.clear();
  size_ = 0;
  isLoaded_ = false;
  ensureLoaded();
}

const std::map<std::u16string, std::u16string>& StorageCopy::items() {
  ensureLoaded();
  return items_;
}

void StorageCopy::send(const std::u16string* key, const std::u16string* value) {
  ipc::ChangeStorage m{.isSession = isSession_};
  if (key) m.key.push_back(ipc::Bytes::of(bytesOf(*key)));
  if (value) m.value.push_back(ipc::Bytes::of(bytesOf(*value)));
  if (key) {
    ++pending_[*key];
  } else {
    ++pendingClears_;
  }
  send_(std::move(m));
}

bool StorageCopy::set(const std::u16string& key, const std::u16string& value) {
  ensureLoaded();
  const auto it = items_.find(key);
  if (it != items_.end() && it->second == value) return true;
  const size_t without = size_ - (it == items_.end() ? 0 : sizeOf(key, it->second));
  if (without + sizeOf(key, value) > ipc::kMaxStorage) return false;
  size_ = without + sizeOf(key, value);
  items_[key] = value;
  send(&key, &value);
  return true;
}

void StorageCopy::remove(const std::u16string& key) {
  ensureLoaded();
  const auto it = items_.find(key);
  if (it == items_.end()) return;
  size_ -= sizeOf(key, it->second);
  items_.erase(it);
  send(&key, nullptr);
}

void StorageCopy::clear() {
  ensureLoaded();
  if (items_.empty()) return;
  items_.clear();
  size_ = 0;
  send(nullptr, nullptr);
}

std::optional<StorageCopy::Change> StorageCopy::onChanged(const ipc::StorageChanged& m) {
  Change c;
  const auto take = [](const std::vector<ipc::Bytes>& from, std::optional<std::u16string>& to) {
    if (from.empty()) return true;
    const auto bytes = from[0].take(ipc::kMaxStorage);
    to = bytes ? textOf(*bytes) : std::nullopt;
    return to.has_value();
  };
  if (!take(m.key, c.key) || !take(m.oldValue, c.oldValue) || !take(m.value, c.value)) return std::nullopt;
  if (m.isOwn) {
    if (!c.key) {
      pendingClears_ -= pendingClears_ > 0 ? 1 : 0;
    } else if (const auto it = pending_.find(*c.key); it != pending_.end() && --it->second == 0) {
      pending_.erase(it);
    }
    return c;
  }
  if (!isLoaded_ || m.version <= version_) return c;  // it is in there already, or will be
  version_ = m.version;
  if (pendingClears_ > 0) return c;
  const auto drop = [this](auto it) {
    size_ -= sizeOf(it->first, it->second);
    return items_.erase(it);
  };
  if (!c.key) {
    for (auto it = items_.begin(); it != items_.end();) it = pending_.contains(it->first) ? std::next(it) : drop(it);
  } else if (!pending_.contains(*c.key)) {
    if (const auto it = items_.find(*c.key); it != items_.end()) drop(it);
    if (c.value) {
      size_ += sizeOf(*c.key, *c.value);
      items_[*c.key] = *c.value;
    }
  }
  return c;
}

}  // namespace twb::renderer
