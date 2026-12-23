#include "base/log.h"

#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace twb {
namespace {

LogLevel levelFromEnv() {
  const char* env = std::getenv("TWB_LOG");
  std::string_view v = env ? env : "";
  if (v == "debug") return LogLevel::Debug;
  if (v == "info") return LogLevel::Info;
  if (v == "error") return LogLevel::Error;
  return LogLevel::Warning;
}

std::atomic<LogLevel>& threshold() {
  static std::atomic<LogLevel> level{levelFromEnv()};
  return level;
}

}  // namespace

void setLogLevel(LogLevel level) { threshold() = level; }

bool logEnabled(LogLevel level) {
  return level == LogLevel::Fatal || level >= threshold().load(std::memory_order_relaxed);
}

LogLine::LogLine(LogLevel level, const char* file, int line) : level_(level) {
  const char* slash = std::strrchr(file, '/');
  out_ << '[' << "DIWEF"[static_cast<int>(level)] << ' ' << ::getpid() << ' '
       << (slash ? slash + 1 : file) << ':' << line << "] ";
}

LogLine::~LogLine() {
  out_ << '\n';
  const std::string s = out_.str();
  [[maybe_unused]] ssize_t n = ::write(STDERR_FILENO, s.data(), s.size());
  if (level_ == LogLevel::Fatal) std::abort();
}

}  // namespace twb
