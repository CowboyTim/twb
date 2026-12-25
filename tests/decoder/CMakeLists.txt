twb_test(decoder_test twb_decoder image_test.cc)
target_include_directories(decoder_test SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(decoder_test PRIVATE "${TWB_DEPS}/lib/libjpeg.a" "${TWB_DEPS}/lib/libz.a")
add_test(NAME decoder COMMAND decoder_test)

twb_test(animation_test twb_decoder animation_test.cc)
target_compile_definitions(animation_test PRIVATE "TWB_SAMPLES=\"${CMAKE_SOURCE_DIR}/fuzz/corpus/image\"")
add_test(NAME animation COMMAND animation_test)

twb_test(decoder_process_test twb_ipc process_test.cc)
target_include_directories(decoder_process_test SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(decoder_process_test PRIVATE twb_sandbox "${TWB_DEPS}/lib/libjpeg.a"
  "${TWB_DEPS}/lib/libz.a")
target_compile_definitions(decoder_process_test PRIVATE
  "TWB_DECODER=\"$<TARGET_FILE:twb-decoder>\"")
add_dependencies(decoder_process_test twb-decoder)
add_test(NAME decoder_process COMMAND decoder_process_test)

set(pngsuite "${CMAKE_SOURCE_DIR}/.deps/pngsuite")
if(EXISTS "${pngsuite}/PngSuite.png")
  twb_test(pngsuite_test twb_decoder pngsuite_test.cc)
  target_compile_definitions(pngsuite_test PRIVATE "TWB_PNGSUITE=\"${pngsuite}\"")
  add_test(NAME pngsuite COMMAND pngsuite_test)
else()
  message(WARNING "The PngSuite test is disabled: ${pngsuite} is missing. Run scripts/deps.sh.")
endif()

twb_test(font_test twb_gfx ../gfx/font_test.cc)
target_compile_definitions(font_test PRIVATE
  "TWB_FONT_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../gfx/fonts\"")
add_test(NAME font COMMAND font_test)
twb_test(font_matcher_test twb_font_matcher ../gfx/font_matcher_test.cc)
target_link_libraries(font_matcher_test PRIVATE twb_gfx)
add_test(NAME font_matcher COMMAND font_matcher_test)
