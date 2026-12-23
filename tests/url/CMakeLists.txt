twb_test(url_test twb_url url_test.cc)
add_test(NAME url COMMAND url_test)

add_executable(url_dump url_dump.cc)
target_link_libraries(url_dump PRIVATE twb_url)
set(TWB_WPT_URL "${CMAKE_SOURCE_DIR}/.deps/wpt-url" CACHE PATH "URL tests, from scripts/deps.sh")
if(EXISTS "${TWB_WPT_URL}/urltestdata.json")
  add_test(NAME url.wpt COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/wpt_test.py"
    $<TARGET_FILE:url_dump> "${TWB_WPT_URL}" "${CMAKE_CURRENT_SOURCE_DIR}/expected-failures.txt")
else()
  message(WARNING "The URL standard's tests are disabled: run scripts/deps.sh.")
endif()
