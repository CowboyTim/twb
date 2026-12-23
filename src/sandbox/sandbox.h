#pragma once

namespace twb::sandbox {

enum class Policy {
  // Computes on data it was given: no files, no sockets, no other processes and
  // no executable memory. Any other system call ends the process.
  Renderer,
  // Uses the graphics driver and the display server. Drivers differ too much
  // for a list of allowed calls, so this one forbids what they never need:
  // files outside system directories, the network, and running programs.
  Gpu,
};

// Confines the calling process for good. Call it before starting threads and
// before reading any input. Ends the process if a layer cannot be applied.
void enter(Policy policy);

}  // namespace twb::sandbox
