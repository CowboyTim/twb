#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "base/unique_fd.h"

namespace twb::storage {

std::optional<std::string> readFile(const std::string& path);

// Writes a file so that, whatever happens, either the old or the new content is
// there afterwards. Only the user may read it. Returns false and logs the
// reason if it fails.
bool replaceFile(const std::string& path, std::string_view content);

// Creates the directory and its parents, for the user only. Returns false and
// logs the reason if it cannot be used.
bool makeDirectory(const std::string& path);

// Holds a lock on the file, which it creates, until the descriptor is closed or
// the process ends. Returns an invalid one if someone else has the lock.
UniqueFd lockFile(const std::string& path);

// Writes all of it; false on any error, such as a full disk.
bool writeAll(int fd, std::span<const uint8_t> data);
// Makes a rename in this file's directory permanent.
void syncDirectoryOf(const std::string& path);

uint32_t crc32(std::span<const uint8_t> data, uint32_t previous = 0);

}  // namespace twb::storage
