#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "js/ast.h"
#include "js/vm.h"

namespace twb::js {

struct ParseError {
  std::string message;
  uint32_t line = 0, column = 0;
};

// Null with an error if the text is not valid. Only the function made by
// parseFunction() has a body that is not a list of statements at the top.
std::unique_ptr<Program> parseProgram(VM& vm, std::u16string_view source, ProgramKind kind,
                                      const EvalContext& context, ParseError& error);
// For the Function constructor: the text is "function anonymous(..\n) {\n..\n}"
// with the parameters and the body also checked on their own.
std::unique_ptr<Program> parseFunction(VM& vm, std::u16string_view source, std::u16string_view parameters,
                                       std::u16string_view body, bool isAsync, bool isGenerator, ParseError& error);

}  // namespace twb::js
