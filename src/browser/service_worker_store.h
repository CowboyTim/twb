#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "browser/service_worker_state.h"
#include "storage/record_log.h"

namespace twb::browser {

// The registrations of service workers, and their script bodies, of one
// session. Per origin there is a record log in the directory, named as
// SiteStorage names the localStorage of that origin, and a file for each body:
// "<the log's name without .log>.<32 random hex digits>". The record of a
// registration names its files, which are written, and synced by rename, before
// the record. Without a directory everything is kept in memory.
//
// Files of an origin that no record names are removed when the origin's log is
// first read. Nothing else in the directory is ever touched.
class ServiceWorkerStore {
 public:
  explicit ServiceWorkerStore(std::string directory) : directory_(std::move(directory)) {}
  ~ServiceWorkerStore();
  ServiceWorkerStore(const ServiceWorkerStore&) = delete;
  ServiceWorkerStore& operator=(const ServiceWorkerStore&) = delete;

  // The registrations of an origin. Damaged records are dropped, and so is a
  // version whose file is missing or of another size. Empty for an origin that
  // cannot have any.
  std::vector<PersistedRegistration> load(const std::string& origin);

  // Writes a body and returns its file name, or "" if it cannot be written.
  std::string writeBody(const std::string& origin, std::string_view body);
  std::optional<std::string> readBody(const std::string& origin, const std::string& file);
  void removeFiles(const std::string& origin, const std::vector<std::string>& files);

  // Writes the record of a registration with its key, replacing the old one. False
  // if it cannot be written, or if it is over a limit of the contract.
  bool save(const std::string& origin, const PersistedRegistration& registration);
  void erase(const std::string& origin, uint64_t key);

  // Removes everything, or what belongs to one origin. The logs are closed.
  void clear();
  void clear(const std::string& origin);

  // The record as it is written, and back. Nullopt for anything damaged.
  static std::string encode(const PersistedRegistration& registration);
  static std::optional<PersistedRegistration> decode(std::string_view record);

 private:
  struct Origin {
    std::unique_ptr<storage::RecordLog> log;  // not in memory
    bool loaded = false;
    std::map<uint64_t, PersistedRegistration> records;
    std::map<std::string, std::string> bodies;  // in memory only
  };

  Origin& open(const std::string& origin);
  // Opens the log of the origin, which makes its file if there is none. False if it cannot be opened.
  bool openLog(const std::string& origin, Origin& o);
  // Removes the body files of the origin that no record of `o` names. Done once per origin, at its first use.
  void removeOrphans(const std::string& origin, const Origin& o);
  // The origins whose orphans were removed in this run: a clear() of an origin does not make its next use list again.
  std::set<std::string> swept_;
  std::string pathOf(const std::string& origin) const;
  bool validFile(const std::string& origin, const std::string& file) const;

  const std::string directory_;
  std::map<std::string, Origin> origins_;
};

}  // namespace twb::browser
