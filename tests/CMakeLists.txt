add_library(twb_test_main STATIC main.cc)
target_include_directories(twb_test_main PUBLIC .)
target_link_libraries(twb_test_main PUBLIC twb_flags)

function(twb_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE twb_test_main twb_net)
endfunction()

twb_test(base_test base/base_test.cc)
add_test(NAME base COMMAND base_test)
twb_test(alt_svc_test net/alt_svc_test.cc)
add_test(NAME alt_svc COMMAND alt_svc_test)

set(TWB_TEST_PYTHON "${CMAKE_SOURCE_DIR}/.deps/venv/bin/python" CACHE FILEPATH
  "Python with the packages from tests/requirements.txt")
twb_test(transport_test net/transport_test.cc)
if(EXISTS "${TWB_TEST_PYTHON}")
  # One ctest entry per TEST(), so that they run in parallel.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS net/transport_test.cc)
  file(STRINGS net/transport_test.cc cases REGEX "^TEST\\(")
  foreach(case ${cases})
    string(REGEX REPLACE "^TEST\\(([a-z0-9_]+)\\).*" "\\1" case "${case}")
    add_test(NAME transport.${case} COMMAND "${TWB_TEST_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/net/server.py" $<TARGET_FILE:transport_test> ${case})
    set_tests_properties(transport.${case} PROPERTIES TIMEOUT 60)
  endforeach()
else()
  message(WARNING "Transport tests are disabled: ${TWB_TEST_PYTHON} is missing. See README.md.")
endif()
