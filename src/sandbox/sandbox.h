#pragma once

#include <string>
#include <vector>

namespace twb::sandbox {

enum class Policy {
  // Computes on data it was given: no files, no sockets, no other processes and
  // no executable memory. Any other system call ends the process.
  Renderer,
  // Uses the graphics driver and the display server. Drivers differ too much
  // for a list of allowed calls, so this one forbids what they never need:
  // files outside system directories, the network, and running programs.
  Gpu,
  // Connects to the internet. Reads only what that takes: libraries, among them
  // the modules for name resolution, system configuration and certificates. It
  // writes only the files it is given, starts no processes and accepts no connections.
  Network,
};

// Confines the calling process for good. Call it before starting threads and
// before reading any input. Ends the process if a layer cannot be applied.
// In addition to what the policy allows, files in `readable` may be read, and
// those in the directories in `writable` created, changed and removed.
void enter(Policy policy, const std::vector<std::string>& readable = {},
           const std::vector<std::string>& writable = {});

}  // namespace twb::sandbox
