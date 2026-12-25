add_library(twb_decoder STATIC avif.cc gif.cc image.cc jpeg.cc png.cc webp.cc)
target_link_libraries(twb_decoder PUBLIC twb_base)
target_include_directories(twb_decoder SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(twb_decoder PRIVATE "${TWB_DEPS}/lib/libpng16.a" "${TWB_DEPS}/lib/libjpeg.a"
  "${TWB_DEPS}/lib/libz.a" "${TWB_DEPS}/lib/libgif.a" "${TWB_DEPS}/lib/libwebpdemux.a" "${TWB_DEPS}/lib/libwebp.a"
  "${TWB_DEPS}/lib/libsharpyuv.a" "${TWB_DEPS}/lib/libavif.a" "${TWB_DEPS}/lib/libdav1d.a" m)

add_executable(twb-decoder main.cc)
target_link_libraries(twb-decoder PRIVATE twb_decoder twb_ipc twb_sandbox)
# The browser looks for its child processes next to itself.
set_target_properties(twb-decoder PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# For the browser process, which picks fonts; renderers only get open files.
add_library(twb_font_matcher STATIC ../gfx/font_matcher.cc)
target_link_libraries(twb_font_matcher PUBLIC twb_base)
target_include_directories(twb_font_matcher SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(twb_font_matcher PRIVATE "${TWB_DEPS}/lib/libfontconfig.a"
  "${TWB_DEPS}/lib/libexpat.a" "${TWB_DEPS}/lib/libfreetype.a")
