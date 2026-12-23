twb_fuzz(image twb_decoder)
target_include_directories(fuzz_image SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(fuzz_image PRIVATE "${TWB_DEPS}/lib/libz.a")
