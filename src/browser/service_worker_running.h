#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <utility>

#include "browser/service_worker_state.h"

namespace twb::browser {

// Which process runs which version. A version has one process at a time, and a process is the current one of its
// version only: a message or an exit of any other is ignored. Without processes: unit tested.
class RunningVersions {
 public:
  // The process of the version, or zero.
  uint32_t processOf(VersionId version) const {
    const auto it = processOf_.find(version);
    return it == processOf_.end() ? 0 : it->second;
  }
  // The version that the process runs, if it is the current process of one.
  std::optional<VersionId> versionOf(uint32_t process) const {
    const auto it = versionOf_.find(process);
    if (it == versionOf_.end()) return std::nullopt;
    return it->second;
  }
  size_t size() const { return processOf_.size(); }
  // Makes the process the one of the version. The version must not have one: forgetVersion() first.
  void start(VersionId version, uint32_t process) {
    processOf_[version] = process;
    versionOf_[process] = version;
  }
  // Forgets the process of the version, and returns it, or zero if there was none.
  uint32_t forgetVersion(VersionId version) {
    const auto it = processOf_.find(version);
    if (it == processOf_.end()) return 0;
    const uint32_t process = it->second;
    processOf_.erase(it);
    versionOf_.erase(process);
    return process;
  }
  // Forgets the process, and returns its version if it was the current process of one.
  std::optional<VersionId> forgetProcess(uint32_t process) {
    const auto it = versionOf_.find(process);
    if (it == versionOf_.end()) return std::nullopt;
    const VersionId version = it->second;
    versionOf_.erase(it);
    processOf_.erase(version);
    return version;
  }

 private:
  std::map<VersionId, uint32_t> processOf_;
  std::map<uint32_t, VersionId> versionOf_;
};

// Numbers the starts of the versions, in order of asking. A start that has its number may still be waiting for room,
// or running. A report about a run is only for the start that is the latest of its version: a run that has ended, and
// whose version has ended or started again since, is stale, and what it reports is not for the version any more.
class StartNumbers {
 public:
  // A new start of the version, which is the latest one from now on. Numbers are never zero.
  uint64_t begin(VersionId version) {
    latest_[version] = ++last_;
    return last_;
  }
  bool isLatest(VersionId version, uint64_t number) const {
    const auto it = latest_.find(version);
    return number != 0 && it != latest_.end() && it->second == number;
  }
  // The version has ended: none of its starts is the latest any more.
  void end(VersionId version) { latest_.erase(version); }

 private:
  uint64_t last_ = 0;
  std::map<VersionId, uint64_t> latest_;
};

// The starts that wait for room, in order. Bounded by their number and by their bytes, as what they keep is copied.
template <typename T>
class StartQueue {
 public:
  StartQueue(size_t maxStarts, size_t maxBytes) : maxStarts_(maxStarts), maxBytes_(maxBytes) {}

  struct Entry {
    VersionId version = 0;
    T value{};
    size_t bytes = 0;
  };
  // False, and nothing is kept, if there is no room for it.
  bool push(VersionId version, T value, size_t bytes) {
    if (entries_.size() >= maxStarts_ || bytes > maxBytes_ - bytes_) return false;
    bytes_ += bytes;
    entries_.push_back(Entry{version, std::move(value), bytes});
    return true;
  }
  // The first start that waits, in order; nothing if none does.
  std::optional<Entry> pop() {
    if (entries_.empty()) return std::nullopt;
    Entry first = std::move(entries_.front());
    entries_.pop_front();
    bytes_ -= first.bytes;
    return first;
  }
  // Removes the starts of a version, which are not to run any more.
  void drop(VersionId version) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->version != version) {
        ++it;
        continue;
      }
      bytes_ -= it->bytes;
      it = entries_.erase(it);
    }
  }
  size_t size() const { return entries_.size(); }
  size_t bytes() const { return bytes_; }

 private:
  size_t maxStarts_, maxBytes_;
  size_t bytes_ = 0;
  std::deque<Entry> entries_;
};

// The delay until the earliest of the times of the service workers and of their fetches, from `steady` on; -1 if
// neither has one. Never negative otherwise: a time that has come is now.
inline int64_t serviceTimerDelay(std::optional<int64_t> workersAt, std::optional<int64_t> fetchesAt, int64_t steady) {
  if (!workersAt && !fetchesAt) return -1;
  const int64_t due = std::min(workersAt.value_or(INT64_MAX), fetchesAt.value_or(INT64_MAX));
  return std::max<int64_t>(0, due - steady);
}

}  // namespace twb::browser
