#include <cstdint>

#include "js/ast.h"
#include "js/bytecode.h"
#include "js/module.h"
#include "js/parser.h"
#include "js/vm.h"

// Parses and compiles, without running anything.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::js;
  static auto* vm = new VM();
  const std::u16string text = fromUtf8({reinterpret_cast<const char*>(data), size});
  if (size % 2) {
    Module::parse(*vm, text, "fuzz");
  } else {
    auto* source = vm->heap().make<Source>(text, "fuzz");
    ParseError error;
    if (const auto program = parseProgram(*vm, source->text, ProgramKind::Script, {}, error)) {
      compile(*vm, *program, source, nullptr, nullptr, nullptr);
    } else if (error.message.empty() || error.line == 0) {
      std::abort();
    }
  }
  vm->takeException();
  static int runs = 0;
  if (++runs % 64 == 0) vm->heap().collect();
  return 0;
}
