#include "network/http_cache.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <optional>
#include <unordered_set>

#include "base/log.h"
#include "base/strings.h"
#include "ipc/serialize.h"
#include "storage/file.h"

namespace twb::network {
namespace {

constexpr Time kSaveUseAfter = 86400;
constexpr std::string_view kBodyPrefix = "body-";

// All values of a header, joined with commas.
template <typename Headers>
std::optional<std::string> headerValue(const Headers& headers, std::string_view name) {
  std::optional<std::string> out;
  for (const auto& h : headers) {
    if (!equalsIgnoreAsciiCase(h.name, name)) continue;
    out = out ? *out + ", " + h.value : h.value;
  }
  return out;
}

template <typename Handler>
void forEachItem(std::string_view list, const Handler& handler) {
  while (!list.empty()) {
    bool quoted = false;
    size_t end = 0;
    for (; end < list.size() && (quoted || list[end] != ','); ++end) {
      if (list[end] == '"') quoted = !quoted;
      if (list[end] == '\\' && quoted && end + 1 < list.size()) ++end;
    }
    if (const auto item = trimHttpSpace(list.substr(0, end)); !item.empty()) handler(item);
    list.remove_prefix(std::min(end + 1, list.size()));
  }
}

struct CacheControl {
  bool noStore = false, noCache = false;
  std::optional<Time> maxAge;
};

std::optional<Time> seconds(std::string_view s) {
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
  constexpr Time kMost = Time{1} << 31;
  uint64_t n = 0;
  const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (s.empty() || end != s.data() + s.size()) return std::nullopt;
  return error == std::errc() && n < static_cast<uint64_t>(kMost) ? static_cast<Time>(n) : kMost;
}

template <typename Headers>
CacheControl cacheControl(const Headers& headers) {
  CacheControl out;
  const auto value = headerValue(headers, "Cache-Control");
  if (!value) {
    out.noCache = equalsIgnoreAsciiCase(headerValue(headers, "Pragma").value_or(""), "no-cache");
    return out;
  }
  forEachItem(*value, [&](std::string_view item) {
    const size_t equals = item.find('=');
    const std::string name = toAsciiLower(trimHttpSpace(item.substr(0, equals)));
    if (name == "no-store") out.noStore = true;
    if (name == "no-cache") out.noCache = true;  // even if it names certain headers
    if (name == "max-age" && !out.maxAge) {
      // What cannot be read is taken as stale.
      out.maxAge = equals == std::string_view::npos
                       ? 0 : seconds(trimHttpSpace(item.substr(equals + 1))).value_or(0);
    }
  });
  return out;
}

// Headers about this one transfer, and those acted upon when they arrive.
bool isKept(std::string_view name) {
  for (const std::string_view n :
       {"Set-Cookie", "Strict-Transport-Security", "Alt-Svc", "Connection", "Keep-Alive", "Proxy-Connection",
        "Transfer-Encoding", "Trailer", "Upgrade", "Content-Length", "Content-Encoding"}) {
    if (equalsIgnoreAsciiCase(name, n)) return false;
  }
  return true;
}

std::optional<Time> dateHeader(const CacheEntry& e, std::string_view name) {
  const auto value = headerValue(e.headers, name);
  return value ? parseHttpDate(*value) : std::nullopt;
}

}  // namespace

// ---- Storage ----

HttpCache::HttpCache(std::string directory, uint64_t maxBytes)
    : directory_(std::move(directory)), maxBytes_(maxBytes) {
  if (directory_.empty()) return;
  std::unordered_map<std::string, CacheEntry> loaded;
  index_ = storage::RecordLog::open(
      directory_ + "/index",
      [&](std::string_view key, std::optional<std::string_view> value) {
        const std::string k(key);
        loaded.erase(k);
        if (!value) return;
        auto e = ipc::decode<CacheEntry>({reinterpret_cast<const uint8_t*>(value->data()), value->size()});
        if (e) loaded.emplace(k, std::move(*e));
      },
      [this](const storage::RecordLog::Put& put) {
        for (const auto& [key, item] : items_) {
          CacheEntry e = item.entry;
          const auto bytes = ipc::encode(std::move(e));
          put(key, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        }
      });
  std::vector<std::pair<Time, const std::string*>> byUse;
  for (const auto& [key, e] : loaded) byUse.emplace_back(e.lastUsed, &key);
  std::sort(byUse.begin(), byUse.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::unordered_set<std::string> files;
  for (const auto& [time, key] : byUse) {
    CacheEntry& e = loaded[*key];
    nextBody_ = std::max(nextBody_, e.bodyId + 1);
    files.insert(std::string(kBodyPrefix) + std::to_string(e.bodyId));
    total_ += costOf(*key, e);
    items_.emplace(*key, Item{std::move(e), nullptr, order_.insert(order_.end(), *key)});
  }
  // Bodies without an entry are left when the process ends in between.
  if (DIR* dir = ::opendir(directory_.c_str())) {
    while (const dirent* f = ::readdir(dir)) {
      const std::string name = f->d_name;
      if (name.starts_with(kBodyPrefix) && !files.contains(name)) {
        ::unlink((directory_ + "/" + name).c_str());
      }
    }
    ::closedir(dir);
  }
  shrink();
}

std::string HttpCache::pathOf(uint64_t id) const {
  return directory_ + "/" + std::string(kBodyPrefix) + std::to_string(id);
}

uint64_t HttpCache::costOf(const std::string& key, const CacheEntry& e) {
  uint64_t cost = e.bodySize + key.size() + 512;
  for (const CacheHeader& h : e.headers) cost += h.name.size() + h.value.size();
  return cost;
}

const CacheEntry* HttpCache::find(const std::string& key) const {
  const auto it = items_.find(key);
  return it == items_.end() ? nullptr : &it->second.entry;
}

HttpCache::Body HttpCache::body(const std::string& key) {
  const auto it = items_.find(key);
  if (it == items_.end()) return nullptr;
  if (directory_.empty()) return it->second.body;
  const CacheEntry& e = it->second.entry;
  if (auto content = storage::readFile(pathOf(e.bodyId)); content && content->size() == e.bodySize) {
    auto bytes = std::make_shared<std::vector<uint8_t>>(content->begin(), content->end());
    if (storage::crc32(*bytes) == e.bodyCrc) return bytes;
  }
  TWB_LOG(Info) << "a damaged cache entry";
  remove(key);
  return nullptr;
}

void HttpCache::save(const std::string& key, const CacheEntry& e) {
  if (!index_) return;
  const auto bytes = ipc::encode(e);
  index_->put(key, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

void HttpCache::store(const std::string& key, CacheEntry entry, std::vector<uint8_t> body) {
  remove(key);
  if (body.size() > kMaxBody || (!directory_.empty() && !index_)) return;
  entry.bodyId = nextBody_++;
  entry.bodySize = body.size();
  entry.bodyCrc = storage::crc32(body);
  entry.lastUsed = entry.received;
  if (!directory_.empty()) {
    const std::string path = pathOf(entry.bodyId);
    const UniqueFd file(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (!file || !storage::writeAll(file.get(), body)) {
      TWB_LOG(Warning) << "cannot write to the cache: " << std::strerror(errno);
      ::unlink(path.c_str());
      return;
    }
  }
  total_ += costOf(key, entry);
  Item item{std::move(entry), nullptr, order_.insert(order_.end(), key)};
  if (directory_.empty()) item.body = std::make_shared<std::vector<uint8_t>>(std::move(body));
  const Item& stored = items_.emplace(key, std::move(item)).first->second;
  save(key, stored.entry);
  shrink();
}

void HttpCache::update(const std::string& key, CacheEntry entry) {
  const auto it = items_.find(key);
  if (it == items_.end()) return;
  const CacheEntry& old = it->second.entry;
  entry.bodyId = old.bodyId;
  entry.bodySize = old.bodySize;
  entry.bodyCrc = old.bodyCrc;
  total_ -= costOf(key, old);
  total_ += costOf(key, entry);
  it->second.entry = std::move(entry);
  save(key, it->second.entry);
}

void HttpCache::touch(const std::string& key, Time now) {
  const auto it = items_.find(key);
  if (it == items_.end()) return;
  order_.splice(order_.end(), order_, it->second.position);
  CacheEntry& e = it->second.entry;
  if (now - e.lastUsed < kSaveUseAfter) return;
  e.lastUsed = now;
  save(key, e);
}

void HttpCache::remove(const std::string& key) {
  const auto it = items_.find(key);
  if (it == items_.end()) return;
  const Item item = std::move(it->second);
  const std::string name = key;  // it may be the string in order_
  total_ -= costOf(name, item.entry);
  items_.erase(it);
  order_.erase(item.position);
  if (index_) index_->erase(name);
  if (!directory_.empty()) ::unlink(pathOf(item.entry.bodyId).c_str());
}

void HttpCache::shrink() {
  if (total_ <= maxBytes_) return;
  while (total_ > maxBytes_ / 10 * 9 && !order_.empty()) remove(order_.front());
}

void HttpCache::clear() {
  if (!directory_.empty()) {
    for (const auto& [key, item] : items_) ::unlink(pathOf(item.entry.bodyId).c_str());
  }
  items_.clear();
  order_.clear();
  total_ = 0;
  if (index_) index_->compact();
}

// ---- Rules ----

bool isStorable(const net::ResponseHead& head) {
  switch (head.status) {
    case 200: case 203: case 300: case 301: case 308: case 404: case 410: break;
    default: return false;
  }
  if (cacheControl(head.headers).noStore) return false;
  if (const std::string* length = head.find("Content-Length")) {
    const auto n = seconds(*length);
    if (n && *n > static_cast<Time>(HttpCache::kMaxBody)) return false;
  }
  bool ok = true;
  forEachItem(headerValue(head.headers, "Vary").value_or(""), [&](std::string_view name) {
    if (name == "*") ok = false;
  });
  return ok;
}

CacheEntry makeEntry(const net::Request& request, const net::ResponseHead& head, Time requested, Time received) {
  CacheEntry e;
  e.status = head.status;
  for (const net::Header& h : head.headers) {
    if (isKept(h.name)) e.headers.push_back({h.name, h.value});
  }
  forEachItem(headerValue(head.headers, "Vary").value_or(""), [&](std::string_view name) {
    e.varying.push_back({std::string(name), headerValue(request.headers, name).value_or("")});
  });
  e.requested = requested;
  e.received = received;
  return e;
}

bool matchesVary(const CacheEntry& entry, const net::Request& request) {
  return std::all_of(entry.varying.begin(), entry.varying.end(), [&](const CacheHeader& h) {
    return headerValue(request.headers, h.name).value_or("") == h.value;
  });
}

bool isFresh(const CacheEntry& entry, Time now) {
  const CacheControl control = cacheControl(entry.headers);
  // The clock may have been set back.
  if (control.noCache || now < entry.received) return false;
  const Time date = dateHeader(entry, "Date").value_or(entry.received);
  Time lifetime = 0;
  if (control.maxAge) {
    lifetime = *control.maxAge;
  } else if (headerValue(entry.headers, "Expires")) {
    // An invalid date, often "0", means that it has expired.
    if (const auto expires = dateHeader(entry, "Expires")) lifetime = *expires - date;
  } else if (const auto modified = dateHeader(entry, "Last-Modified")) {
    lifetime = std::min<Time>((date - *modified) / 10, 7 * 86400);
  }
  const Time apparent = std::max<Time>(0, entry.received - date);
  const Time stated = seconds(headerValue(entry.headers, "Age").value_or("")).value_or(0);
  const Time age = std::max(apparent, stated + (entry.received - entry.requested)) + (now - entry.received);
  return age < lifetime;
}

bool addValidators(const CacheEntry& entry, net::Request& request) {
  // These go back into a request, so they must not be able to end a line there.
  const auto usable = [&](const char* name) {
    auto value = headerValue(entry.headers, name);
    const bool isClean = value && std::none_of(value->begin(), value->end(), [](char c) {
      return (static_cast<uint8_t>(c) < 0x20 && c != '\t') || c == 0x7F;
    });
    return isClean ? value : std::nullopt;
  };
  const auto tag = usable("ETag");
  const auto modified = usable("Last-Modified");
  if (tag) request.headers.push_back({"If-None-Match", *tag});
  if (modified) request.headers.push_back({"If-Modified-Since", *modified});
  return tag || modified;
}

void refresh(CacheEntry& entry, const net::ResponseHead& head, Time requested, Time received) {
  // The new ones replace all of the same name.
  std::erase_if(entry.headers, [&](const CacheHeader& old) {
    return head.find(old.name) != nullptr && isKept(old.name);
  });
  for (const net::Header& h : head.headers) {
    if (isKept(h.name)) entry.headers.push_back({h.name, h.value});
  }
  entry.requested = requested;
  entry.received = entry.lastUsed = received;
}

}  // namespace twb::network
