twb_test(html_parser_test twb_html parser_test.cc)
add_test(NAME html_parser COMMAND html_parser_test)
twb_test(html_encoding_test twb_html encoding_test.cc)
add_test(NAME html_encoding COMMAND html_encoding_test)
twb_test(html_xml_test twb_html xml_test.cc)
add_test(NAME html_xml COMMAND html_xml_test)

# The html5lib tests. The Python script reads them, html5lib_dump parses, and the
# script compares.
add_executable(html5lib_dump html5lib_dump.cc)
target_link_libraries(html5lib_dump PRIVATE twb_html)
set(html5lib "${CMAKE_SOURCE_DIR}/.deps/html5lib-tests")
if(EXISTS "${html5lib}/tree-construction")
  foreach(suite tree tokenizer encoding)
    add_test(NAME html5lib.${suite} COMMAND Python3::Interpreter -I
      "${CMAKE_CURRENT_SOURCE_DIR}/html5lib_test.py" $<TARGET_FILE:html5lib_dump> "${html5lib}"
      ${suite})
    set_tests_properties(html5lib.${suite} PROPERTIES TIMEOUT 300)
  endforeach()
else()
  message(WARNING "The html5lib tests are disabled: ${html5lib} is missing. Run scripts/deps.sh.")
endif()
