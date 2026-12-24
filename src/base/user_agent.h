#pragma once

namespace twb {

// What servers and scripts are told about the browser. The same for everybody.
#ifdef __aarch64__
inline constexpr char kPlatform[] = "Linux aarch64";
inline constexpr char kUserAgent[] = "Mozilla/5.0 (X11; Linux aarch64) TWB/0.1";
#else
inline constexpr char kPlatform[] = "Linux x86_64";
inline constexpr char kUserAgent[] = "Mozilla/5.0 (X11; Linux x86_64) TWB/0.1";
#endif

}  // namespace twb
