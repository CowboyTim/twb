add_library(twb_js STATIC bigint.cc compiler.cc function.cc heap.cc interpreter.cc lexer.cc module.cc numbers.cc
  object.cc operations.cc parser.cc realm.cc regexp.cc string.cc vm.cc
  builtins/array.cc builtins/buffers.cc builtins/collections.cc builtins/date.cc builtins/error.cc
  builtins/function.cc builtins/generators.cc builtins/globals.cc builtins/intl.cc builtins/intl_date.cc
  builtins/intl_locale.cc builtins/intl_number.cc builtins/intl_text.cc builtins/iterators.cc builtins/json.cc
  builtins/math.cc builtins/number.cc builtins/object.cc builtins/promise.cc builtins/proxy.cc
  builtins/regexp.cc builtins/string.cc builtins/symbol.cc)
target_link_libraries(twb_js PUBLIC twb_base PRIVATE icu)
if(TWB_SANITIZE OR TWB_FUZZ)
  # Otherwise variables may live outside of the stack, where the collector does
  # not look.
  target_compile_options(twb_js PUBLIC $<IF:$<CXX_COMPILER_ID:GNU>,--param=asan-use-after-return=0,-fsanitize-address-use-after-return=never>)
endif()

add_executable(twb-js ../tools/js.cc)
target_link_libraries(twb-js PRIVATE twb_js)
