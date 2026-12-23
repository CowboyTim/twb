twb_test(mime_test twb_network mime_test.cc)
add_test(NAME mime COMMAND mime_test)

twb_test(network_test twb_ipc network_test.cc)
target_link_libraries(network_test PRIVATE twb_sandbox)
target_compile_definitions(network_test PRIVATE TWB_NETWORK_PATH="$<TARGET_FILE:twb-network>")
add_dependencies(network_test twb-network)
if(EXISTS "${TWB_TEST_PYTHON}")
  # One ctest entry per TEST(), so that they run in parallel.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS network_test.cc)
  file(STRINGS network_test.cc cases REGEX "^TEST\\(")
  foreach(case ${cases})
    string(REGEX REPLACE "^TEST\\(([a-z0-9_]+)\\).*" "\\1" case "${case}")
    add_test(NAME network.${case} COMMAND "${TWB_TEST_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../net/server.py" $<TARGET_FILE:network_test> ${case})
    set_tests_properties(network.${case} PROPERTIES TIMEOUT 60)
  endforeach()
endif()
