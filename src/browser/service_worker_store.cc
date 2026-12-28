#include "browser/service_worker_store.h"

#include <sys/random.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>

#include "base/log.h"
#include "browser/site_storage.h"
#include "storage/file.h"

namespace twb::browser {
namespace {

constexpr uint8_t kFormat = 2;  // 2: the script type is in each version, the URL and type are not in the registration
constexpr size_t kHexDigits = 32;
constexpr size_t kMaxImports = 200;
constexpr uint64_t kMaxBytes = uint64_t{16} << 20;
constexpr std::string_view kLogSuffix = ".log";

bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// The log's name without its suffix: "https_443_a.test".
std::string baseOf(const std::string& origin) {
  std::string name = SiteStorage::fileNameFor(origin);
  if (name.ends_with(kLogSuffix)) name.erase(name.size() - kLogSuffix.size());
  return name;
}

// The key of a record, as its decimal text.
std::optional<uint64_t> parseKey(std::string_view text) {
  if (text.empty() || text.size() > 20) return std::nullopt;
  uint64_t id = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (id > (UINT64_MAX - digit) / 10) return std::nullopt;
    id = id * 10 + digit;
  }
  return id;
}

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

// A body file of `base`: "<base>.<32 hex>".
bool isBodyNameOf(const std::string& base, const std::string& name) {
  if (name.size() != base.size() + 1 + kHexDigits || !name.starts_with(base) || name[base.size()] != '.') return false;
  for (size_t i = base.size() + 1; i < name.size(); ++i) {
    if (!isHex(name[i])) return false;
  }
  return true;
}

// Any file that this store may have written in the directory.
bool isOurName(const std::string& name) {
  if (name.ends_with(kLogSuffix)) return true;
  if (name.size() <= 1 + kHexDigits || name[name.size() - kHexDigits - 1] != '.') return false;
  return isBodyNameOf(name.substr(0, name.size() - kHexDigits - 1), name);
}

// ---- The record ----

class Writer {
 public:
  void u8(uint8_t v) { out_ += static_cast<char>(v); }
  void u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) out_ += static_cast<char>(v >> (8 * i));
  }
  void u64(uint64_t v) {
    for (int i = 0; i < 8; ++i) out_ += static_cast<char>(v >> (8 * i));
  }
  void str(const std::string& s) {
    u32(static_cast<uint32_t>(s.size()));
    out_ += s;
  }
  std::string take() { return std::move(out_); }

 private:
  std::string out_;
};

class Reader {
 public:
  explicit Reader(std::string_view in) : in_(in) {}
  bool u8(uint8_t& v) {
    if (in_.size() < 1) return false;
    v = static_cast<uint8_t>(in_[0]);
    in_.remove_prefix(1);
    return true;
  }
  bool u32(uint32_t& v) {
    if (in_.size() < 4) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(static_cast<uint8_t>(in_[i])) << (8 * i);
    in_.remove_prefix(4);
    return true;
  }
  bool u64(uint64_t& v) {
    if (in_.size() < 8) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(static_cast<uint8_t>(in_[i])) << (8 * i);
    in_.remove_prefix(8);
    return true;
  }
  bool str(std::string& s) {
    uint32_t n = 0;
    if (!u32(n) || n > kMaxRecordString || in_.size() < n) return false;
    s.assign(in_.substr(0, n));
    in_.remove_prefix(n);
    return true;
  }
  bool done() const { return in_.empty(); }

 private:
  std::string_view in_;
};

void writeScript(Writer& w, const Script& s) {
  w.str(s.url);
  w.u8(static_cast<uint8_t>(s.type));
  w.str(s.file);
  w.str(s.mimeType);
  w.str(s.csp);
  w.str(s.referrerPolicy);
  w.u64(s.bytes);
  w.u32(static_cast<uint32_t>(s.imports.size()));
  for (const Import& i : s.imports) {
    w.str(i.url);
    w.str(i.file);
    w.u64(i.bytes);
  }
}

bool readScript(Reader& r, Script& s) {
  uint32_t imports = 0;
  uint8_t type = 0;
  if (!r.str(s.url) || !r.u8(type) || type > 1 || !r.str(s.file) || !r.str(s.mimeType) || !r.str(s.csp) || !r.str(s.referrerPolicy) ||
      !r.u64(s.bytes) || !r.u32(imports) || imports > kMaxImports || s.bytes > kMaxBytes) {
    return false;
  }
  s.type = static_cast<ScriptType>(type);
  s.imports.resize(imports);
  uint64_t total = s.bytes;
  for (Import& i : s.imports) {
    if (!r.str(i.url) || !r.str(i.file) || !r.u64(i.bytes)) return false;
    total += i.bytes;
  }
  return total <= kMaxBytes;
}

}  // namespace

std::string ServiceWorkerStore::encode(const PersistedRegistration& p) {
  Writer w;
  w.u8(kFormat);
  w.u64(p.key);
  w.str(p.scope);
  w.u8(static_cast<uint8_t>(p.updateViaCache));
  w.u64(static_cast<uint64_t>(p.lastCheck));
  for (const std::optional<Script>* slot : {&p.waiting, &p.active}) {
    w.u8(slot->has_value() ? 1 : 0);
    if (*slot) writeScript(w, **slot);
  }
  return w.take();
}

std::optional<PersistedRegistration> ServiceWorkerStore::decode(std::string_view record) {
  Reader r(record);
  PersistedRegistration p;
  uint8_t format = 0;
  uint8_t ucv = 0;
  uint64_t lastCheck = 0;
  if (!r.u8(format) || format != kFormat || !r.u64(p.key) || p.key == 0 || !r.str(p.scope) || !r.u8(ucv) ||
      ucv > 2 || !r.u64(lastCheck)) {
    return std::nullopt;
  }
  p.updateViaCache = static_cast<UpdateViaCache>(ucv);
  p.lastCheck = static_cast<int64_t>(lastCheck);
  for (std::optional<Script>* slot : {&p.waiting, &p.active}) {
    uint8_t present = 0;
    if (!r.u8(present) || present > 1) return std::nullopt;
    if (present) {
      Script s;
      if (!readScript(r, s)) return std::nullopt;
      *slot = std::move(s);
    }
  }
  if (!r.done()) return std::nullopt;
  return p;
}

// ---- Origins ----

std::string ServiceWorkerStore::pathOf(const std::string& origin) const {
  return directory_ + "/" + SiteStorage::fileNameFor(origin);
}

bool ServiceWorkerStore::validFile(const std::string& origin, const std::string& file) const {
  return !directory_.empty() && isBodyNameOf(baseOf(origin), file);
}

bool ServiceWorkerStore::openLog(const std::string& origin, Origin& o) {
  o.log = storage::RecordLog::open(
      pathOf(origin),
      [&o](std::string_view key, std::optional<std::string_view> value) {
        const auto parsed = parseKey(key);
        if (!parsed) return;
        const uint64_t id = *parsed;
        if (!value) {
          o.records.erase(id);
          return;
        }
        const auto record = decode(*value);
        if (record && record->key == id) {
          o.records[id] = *record;
        } else {
          o.records.erase(id);
        }
      },
      [&o](const storage::RecordLog::Put& put) {
        for (const auto& [id, record] : o.records) put(std::to_string(id), encode(record));
      });
  return o.log != nullptr;
}

ServiceWorkerStore::Origin& ServiceWorkerStore::open(const std::string& origin) {
  Origin& o = origins_[origin];
  if (o.loaded) return o;
  o.loaded = true;
  if (directory_.empty() || SiteStorage::fileNameFor(origin).empty()) return o;
  // Only a log that is there is read: asking after an origin leaves no file, and the first save makes the log.
  if (!std::filesystem::exists(pathOf(origin))) {
    removeOrphans(origin, o);
    return o;
  }
  if (!openLog(origin, o)) {
    // Its files are kept: the records that could name them are not known.
    TWB_LOG(Error) << "service workers of " << origin << " cannot be read";
    return o;
  }
  // Versions whose files are missing or of another size are dropped; so are registrations left without a version.
  const auto fileIsIntact = [&](const std::string& file, uint64_t bytes) {
    std::error_code error;
    return validFile(origin, file) && std::filesystem::file_size(directory_ + "/" + file, error) == bytes && !error;
  };
  const auto versionIsIntact = [&](const Script& s) {
    if (!fileIsIntact(s.file, s.bytes)) return false;
    for (const Import& i : s.imports) {
      if (!fileIsIntact(i.file, i.bytes)) return false;
    }
    return true;
  };
  for (auto it = o.records.begin(); it != o.records.end();) {
    PersistedRegistration& r = it->second;
    const bool changed = (r.waiting && !versionIsIntact(*r.waiting)) || (r.active && !versionIsIntact(*r.active));
    if (r.waiting && !versionIsIntact(*r.waiting)) r.waiting.reset();
    if (r.active && !versionIsIntact(*r.active)) r.active.reset();
    if (!r.waiting && !r.active) {
      o.log->erase(std::to_string(it->first));
      it = o.records.erase(it);
      continue;
    }
    if (changed) o.log->put(std::to_string(it->first), encode(r));
    ++it;
  }
  removeOrphans(origin, o);
  return o;
}

// A browser that dies between writing a body and saving its record leaves the body with no record that names it. Such
// files are removed here, once per origin: the directory is listed only at the first use of an origin, and only if the
// directory is there at all, so that no page load lists it.
void ServiceWorkerStore::removeOrphans(const std::string& origin, const Origin& o) {
  if (!swept_.insert(origin).second) return;
  std::error_code error;
  if (!std::filesystem::is_directory(directory_, error)) return;
  std::vector<std::string> named;
  for (const auto& [id, r] : o.records) {
    for (const auto* slot : {&r.waiting, &r.active}) {
      if (!*slot) continue;
      named.push_back((*slot)->file);
      for (const Import& i : (*slot)->imports) named.push_back(i.file);
    }
  }
  const std::string base = baseOf(origin);
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (!isBodyNameOf(base, name) || std::find(named.begin(), named.end(), name) != named.end()) continue;
    std::filesystem::remove(it->path(), error);
    error.clear();
  }
}

std::vector<PersistedRegistration> ServiceWorkerStore::load(const std::string& origin) {
  const Origin& o = open(origin);
  std::vector<PersistedRegistration> all;
  for (const auto& [id, r] : o.records) all.push_back(r);
  return all;
}

std::string ServiceWorkerStore::writeBody(const std::string& origin, std::string_view body) {
  Origin& o = open(origin);
  if (directory_.empty() || SiteStorage::fileNameFor(origin).empty()) {
    std::string name;
    do {
      name = randomHex();
    } while (o.bodies.count(name));
    o.bodies[name] = std::string(body);
    return name;
  }
  // Only writing creates the directory: asking for something leaves no trace.
  if (!storage::makeDirectory(directory_)) return "";
  std::string name;
  do {
    name = baseOf(origin) + "." + randomHex();
  } while (std::filesystem::exists(directory_ + "/" + name));
  if (!storage::replaceFile(directory_ + "/" + name, body)) return "";
  return name;
}

std::optional<std::string> ServiceWorkerStore::readBody(const std::string& origin, const std::string& file) {
  Origin& o = open(origin);
  if (directory_.empty() || SiteStorage::fileNameFor(origin).empty()) {
    const auto it = o.bodies.find(file);
    if (it == o.bodies.end()) return std::nullopt;
    return it->second;
  }
  if (!validFile(origin, file)) return std::nullopt;
  return storage::readFile(directory_ + "/" + file);
}

void ServiceWorkerStore::removeFiles(const std::string& origin, const std::vector<std::string>& files) {
  Origin& o = open(origin);
  // The records that stopped naming these files must be on disk first: otherwise a crash could bring back a
  // record that names files which are gone.
  if (!files.empty() && o.log) o.log->sync();
  for (const std::string& file : files) {
    if (directory_.empty() || SiteStorage::fileNameFor(origin).empty()) {
      o.bodies.erase(file);
    } else if (validFile(origin, file)) {
      std::error_code error;
      std::filesystem::remove(directory_ + "/" + file, error);
    }
  }
}

bool ServiceWorkerStore::save(const std::string& origin, const PersistedRegistration& registration) {
  if (registration.key == 0 || (!registration.waiting && !registration.active)) return false;
  // The limits are per version: a waiting and an active one may each be 16 MiB.
  for (const auto* slot : {&registration.waiting, &registration.active}) {
    if (!*slot) continue;
    uint64_t total = (*slot)->bytes;
    for (const Import& i : (*slot)->imports) total += i.bytes;
    if ((*slot)->imports.size() > kMaxImports || total > kMaxBytes) return false;
  }
  // What does not read back would make the registration vanish at the next start.
  if (!decode(encode(registration))) return false;
  Origin& o = open(origin);
  const bool inMemory = directory_.empty() || SiteStorage::fileNameFor(origin).empty();
  if (!inMemory && !o.log) {
    // The first registration of the origin makes its log, and the directory with it.
    if (!storage::makeDirectory(directory_) || !openLog(origin, o)) return false;
  }
  o.records[registration.key] = registration;
  if (o.log) o.log->put(std::to_string(registration.key), encode(registration));
  return true;
}

void ServiceWorkerStore::erase(const std::string& origin, uint64_t key) {
  Origin& o = open(origin);
  o.records.erase(key);
  if (o.log) o.log->erase(std::to_string(key));
}

void ServiceWorkerStore::clear() {
  origins_.clear();  // closes the logs before their files go
  if (directory_.empty()) return;
  std::error_code error;
  std::vector<std::filesystem::path> files;
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    if (isOurName(it->path().filename().string())) files.push_back(it->path());
  }
  for (const auto& file : files) std::filesystem::remove(file, error);
}

void ServiceWorkerStore::clear(const std::string& origin) {
  origins_.erase(origin);
  if (directory_.empty() || SiteStorage::fileNameFor(origin).empty()) return;
  const std::string base = baseOf(origin);
  std::error_code error;
  std::vector<std::filesystem::path> files;
  for (std::filesystem::directory_iterator it(directory_, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (name == base + std::string(kLogSuffix) || isBodyNameOf(base, name)) files.push_back(it->path());
  }
  for (const auto& file : files) std::filesystem::remove(file, error);
}

ServiceWorkerStore::~ServiceWorkerStore() = default;

}  // namespace twb::browser
