twb_test(page_test twb_page page_test.cc)
target_compile_definitions(page_test PRIVATE
  "TWB_FONT_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../gfx/fonts\"")
add_test(NAME page COMMAND page_test)
twb_test(text_edit_test twb_page text_edit_test.cc)
add_test(NAME text_edit COMMAND text_edit_test)
twb_test(storage_copy_test twb_page storage_copy_test.cc)
add_test(NAME storage_copy COMMAND storage_copy_test)
