#pragma once

#include <string>
#include <vector>

#include "sandbox/process.h"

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
  // Reads what the user can read, and writes only the files it is given. No network, and it
  // starts no processes, but it may ask the user's desktop over D-Bus. Without Landlock only
  // system calls are limited.
  Files,
  // Starts the others, which can never have more rights than it does. So it may do
  // what any of them may, but has only the user's files that it is given. System
  // calls are not limited.
  Browser,
};

// Confines the calling process for good. Call it before starting threads and
// before reading any input. Files are limited by a mount namespace, by Landlock, or
// by both, as far as the system has them. Ends the process if a layer cannot be
// applied. Only for Browser it returns false instead, and logs the reason; and with
// Partial strictness that one goes on without namespaces if there is Landlock.
// In addition to what the policy allows, the files and directories in `readable`
// may be read, and files in the directories in `writable` created, changed and
// removed. Those that do not exist yet are left out.
bool enter(Policy policy, const std::vector<std::string>& readable = {},
           const std::vector<std::string>& writable = {}, Strictness strictness = Strictness::Full);

// As if the kernel had none, for this process and those it forks.
void ignoreLandlockForTests();

// After this, no thread of the process can open a connection to anything. Those it
// has stay. For the GPU process once it has reached the display server: any other
// socket of the user, above all D-Bus, would give access to all the user can do.
void forbidConnections();

}  // namespace twb::sandbox
