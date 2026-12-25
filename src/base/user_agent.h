#pragma once

namespace twb {

// What servers and scripts are told about the browser. The same for everybody.
// It claims to be Firefox: sites choose what they send by this, and many have nothing
// for a name that they do not know. Raise the version along with that of Firefox.
#define TWB_FIREFOX_VERSION "162.0"
#ifdef __aarch64__
#define TWB_PLATFORM "Linux aarch64"
#else
#define TWB_PLATFORM "Linux x86_64"
#endif
inline constexpr char kPlatform[] = TWB_PLATFORM;
inline constexpr char kUserAgent[] =
    "Mozilla/5.0 (X11; " TWB_PLATFORM "; rv:" TWB_FIREFOX_VERSION ") Gecko/20100101 Firefox/" TWB_FIREFOX_VERSION;
#undef TWB_PLATFORM
#undef TWB_FIREFOX_VERSION

}  // namespace twb
