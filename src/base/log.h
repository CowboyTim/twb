#pragma once

#include <sstream>

namespace twb {

enum class LogLevel { Debug, Info, Warning, Error, Fatal };

// Messages below this level are dropped. Defaults to Warning, or to the value
// of TWB_LOG (debug, info, warning, error).
void setLogLevel(LogLevel level);
bool logEnabled(LogLevel level);

// One log line, written to stderr with a single write() on destruction, so
// lines from different processes do not interleave. Fatal aborts.
class LogLine {
 public:
  LogLine(LogLevel level, const char* file, int line);
  ~LogLine();
  LogLine(const LogLine&) = delete;
  LogLine& operator=(const LogLine&) = delete;
  std::ostream& stream() { return out_; }

 private:
  LogLevel level_;
  std::ostringstream out_;
};

}  // namespace twb

#define TWB_LOG(level)                                 \
  if (!::twb::logEnabled(::twb::LogLevel::level)) {    \
  } else                                               \
    ::twb::LogLine(::twb::LogLevel::level, __FILE__, __LINE__).stream()

// Checked in every build type.
#define TWB_CHECK(cond) \
  if (cond) {           \
  } else                \
    TWB_LOG(Fatal) << "check failed: " #cond " "
