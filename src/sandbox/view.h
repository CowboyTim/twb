#pragma once

#include <sys/types.h>

#include <string>
#include <vector>

namespace twb::sandbox {

// What a process may do with a file, or with a directory and all in it.
enum Right : unsigned {
  kRead = 1,
  kExecute = 2,  // also to load libraries
  kWrite = 4,    // also to create and remove files
  kDevice = 8,   // use device files
};
struct Grant {
  std::string path;
  unsigned rights;  // none: a socket, which only has to be found
};

// Moves this process into a mount namespace in which nothing exists but these
// paths; those that are missing are left out. With `ownProc` there is also a
// /proc with the processes of its PID namespace. Call before starting threads.
// Returns the reason if the system does not allow it, and changes nothing then.
std::string enterView(const std::vector<Grant>& grants, bool ownProc);

// Gives up all rights over namespaces that enterView() needs.
void dropCapabilities();

// For the first thing after a clone() with CLONE_NEWUSER; makes only system calls.
struct IdMaps {
  IdMaps();  // before the clone
  char uid[40], gid[40];
};
// Keeps the ids as they are; without this they are those of nobody.
bool mapIds(const IdMaps& maps);
// Lets enterView() work after an exec.
void keepCapabilities();

}  // namespace twb::sandbox
