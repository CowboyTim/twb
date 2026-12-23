// Reads damaged files. The first byte chooses what kind.

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>

#include "base/log.h"
#include "storage/file.h"
#include "storage/json.h"
#include "storage/record_log.h"

namespace {

using namespace twb;
using Map = std::map<std::string, std::string>;

std::unique_ptr<storage::RecordLog> open(const std::string& path, Map& map) {
  return storage::RecordLog::open(
      path,
      [&map](std::string_view key, std::optional<std::string_view> value) {
        map.erase(std::string(key));
        if (value) map.emplace(key, *value);
      },
      [&map](const storage::RecordLog::Put& put) {
        for (const auto& [k, v] : map) put(k, v);
      });
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  setLogLevel(LogLevel::Fatal);
  if (size == 0) return 0;
  const std::string_view input(reinterpret_cast<const char*>(data) + 1, size - 1);
  if (data[0] & 1) {
    const auto json = storage::Json::parse(input);
    if (!json) return 0;
    for (const bool pretty : {false, true}) {
      const std::string text = json->toString(pretty);
      const auto again = storage::Json::parse(text);
      TWB_CHECK(again && again->toString(pretty) == text) << text;
    }
    return 0;
  }
  static const std::string path = "/tmp/twb-fuzz-storage-" + std::to_string(::getpid());
  static const int registered = std::atexit([] { ::unlink(path.c_str()); });
  TWB_CHECK(registered == 0);
  TWB_CHECK(storage::replaceFile(path, input));
  Map map;
  {
    const auto log = open(path, map);
    if (!log) return 0;
    map["key"] = "value";
    log->put("key", "value");
  }
  // Whatever was wrong with it, from now on everything is kept.
  Map again;
  TWB_CHECK(open(path, again) && again == map);
  return 0;
}
