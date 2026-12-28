// Reads what a renderer sends as a CacheQuery or a CachedHead, and a record log of a cache origin that may be damaged.
// The first byte chooses which. Whatever decodes is written again the same way and decodes to the same thing.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/log.h"
#include "browser/cache_match.h"
#include "browser/cache_store.h"
#include "ipc/serialize.h"

using namespace twb;
using namespace twb::browser;

namespace {

template <typename T> std::optional<T> decodeText(std::string_view input) {
  return ipc::decode<T>(std::span(reinterpret_cast<const uint8_t*>(input.data()), input.size()));
}

template <typename T> std::string encodeText(const T& value) {
  const std::vector<uint8_t> bytes = ipc::encode(value);
  return std::string(bytes.begin(), bytes.end());
}

// A directory of this process, for the logs that are read.
const std::string& scratchDirectory() {
  static const std::string directory = [] {
    std::string name = (std::filesystem::temp_directory_path() / "twb-fuzz-cache-XXXXXX").string();
    TWB_CHECK(::mkdtemp(name.data()));
    return name;
  }();
  return directory;
}

void fuzzRecords(std::string_view input) {
  if (const auto query = decodeText<ipc::CacheQuery>(input)) {
    const auto again = decodeText<ipc::CacheQuery>(encodeText(*query));
    TWB_CHECK(again && encodeText(*again) == encodeText(*query));
  }
  const auto head = decodeText<ipc::CachedHead>(input);
  if (!head) return;
  const std::string text = encodeText(*head);
  const auto again = decodeText<ipc::CachedHead>(text);
  TWB_CHECK(again && encodeText(*again) == text);
  // Matching must not crash, whatever the Vary and the headers are.
  std::vector<std::string> names;
  parseVary(head->vary, names);
  (void)cacheMatches(*head, cacheQueryOf(*head));
  (void)cacheUrlKey(head->url, true);
}

// Puts the input in place as the log of an origin, and reads it the way a store does at its first use.
void fuzzLog(std::string_view input) {
  const std::string directory = scratchDirectory();
  const std::string file = "https_443_fuzz.test";
  {
    std::ofstream out(directory + "/" + file, std::ios::binary | std::ios::trunc);
    out.write(input.data(), static_cast<std::streamsize>(input.size()));
  }
  CacheStore store(directory, file, uint64_t{1} << 30);
  if (!store.usable()) return;
  for (const std::string& name : store.names()) {
    const auto cache = store.find(name);
    TWB_CHECK(cache != nullptr);
    for (const auto& [seq, entry] : cache->entries) (void)store.readBody(*entry);
  }
  store.clear();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  setLogLevel(LogLevel::Fatal);
  if (size == 0) return 0;
  const std::string_view input(reinterpret_cast<const char*>(data + 1), size - 1);
  if (data[0] % 2 == 0) {
    fuzzRecords(input);
  } else {
    fuzzLog(input);
  }
  return 0;
}
