#pragma once

#include <functional>
#include <iostream>
#include <string_view>
#include <vector>

// Minimal test harness. Usage: TEST(name) { EXPECT_EQ(a, b); }
// Command line: an optional substring that selects tests by name.

namespace twb::test {

struct Case {
  const char* name;
  void (*run)();
};

inline std::vector<Case>& cases() {
  static std::vector<Case> all;
  return all;
}
inline int failures = 0;

struct Registrar {
  Registrar(const char* name, void (*run)()) { cases().push_back({name, run}); }
};

inline std::ostream& fail(const char* file, int line) {
  ++failures;
  return std::cerr << file << ':' << line << ": ";
}

inline int runAll(int argc, char** argv) {
  const std::string_view filter = argc > 1 ? argv[1] : "";
  int run = 0;
  int failed = 0;
  for (const Case& c : cases()) {
    if (std::string_view(c.name).find(filter) == std::string_view::npos) continue;
    const int before = failures;
    c.run();
    ++run;
    if (failures != before) {
      ++failed;
      std::cerr << "FAILED " << c.name << '\n';
    }
  }
  std::cerr << run - failed << " of " << run << " tests passed\n";
  return run > 0 && failed == 0 ? 0 : 1;
}

}  // namespace twb::test

#define TEST(name)                                                         \
  static void test_##name();                                               \
  static const ::twb::test::Registrar registrar_##name(#name, test_##name); \
  static void test_##name()

#define EXPECT(cond) \
  if (cond) {        \
  } else             \
    ::twb::test::fail(__FILE__, __LINE__) << "expected " #cond "\n"

#define EXPECT_EQ(a, b)                                                     \
  do {                                                                      \
    const auto& va = (a);                                                   \
    const auto& vb = (b);                                                   \
    if (!(va == vb))                                                        \
      ::twb::test::fail(__FILE__, __LINE__)                                 \
          << "expected " #a " == " #b "\n  left:  " << va << "\n  right: " << vb << '\n'; \
  } while (0)
